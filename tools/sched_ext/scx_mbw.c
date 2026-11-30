/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (c) 2026 NVIDIA Corporation.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <signal.h>
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <time.h>
#include <libgen.h>
#include <sys/stat.h>
#include <bpf/bpf.h>
#include <scx/common.h>
#include "scx_mbw.h"
#include "scx_mbw.bpf.skel.h"

const char help_fmt[] =
"A memory bandwidth aware sched_ext scheduler driven by MPAM MBWU monitors.\n"
"\n"
"See the top-level comment in .bpf.c for more details.\n"
"\n"
"Usage: %s -b GROUP[@DOMAIN]=MIBPS [-b ...] [-r PATH] [-i MSEC] [-m CAP]\n"
"       [-s USEC] [-a] [-v]\n"
"\n"
"  -b GROUP[@DOMAIN]=MIBPS\n"
"                Bandwidth budget in MiB/s for the resctrl control group GROUP\n"
"                (\"/\" for the default group). Without DOMAIN the budget\n"
"                applies to the sum over all monitoring domains, otherwise\n"
"                only to DOMAIN, the suffix of a mon_data/mon_<DOMAIN>\n"
"                directory such as NODE_02 or L3_00. May be repeated.\n"
"  -r PATH       resctrl mount point (default: /sys/fs/resctrl)\n"
"  -i MSEC       Bandwidth sampling interval in msecs (default: 100)\n"
"  -m CAP        Minimum number of CPUs a throttled group may use (default: 1)\n"
"  -s USEC       Scheduling slice in usecs (default: 20000)\n"
"  -a            Assign an MBM counter to each managed group on start\n"
"  -v            Print per-domain bandwidth and libbpf debug messages\n"
"  -h            Display this help and exit\n";

#define MAX_BUDGETS	8
#define MAX_DOMAINS	64
#define MAX_PROBES	16
#define BW_HYST		0.05
#define MIB		(1024.0 * 1024.0)

struct domain {
	char		name[32];	/* mon_data/mon_<name>, e.g. NODE_02 */
	u64		bytes;
	bool		valid;
	bool		seen;
	bool		warned;
	double		bw;		/* smoothed bytes/s, negative if unknown */
};

struct budget {
	char		domain[32];	/* empty for the sum over all domains */
	double		limit;		/* bytes/s */
};

struct group {
	char		name[NAME_MAX + 1];
	char		path[PATH_MAX / 2];
	s32		partid;		/* -1 if not probed yet */
	struct budget	budgets[MAX_BUDGETS];
	u32		nr_budgets;
	struct domain	doms[MAX_DOMAINS];
	u32		nr_doms;
	u32		cap;
	u64		last_runtime_ns;
	double		total_bw;
	double		ratio;		/* worst bandwidth / budget, < 0 if unknown */
	double		conc;		/* average number of CPUs used */
};

static struct group groups[MBW_MAX_GROUPS];
static u32 nr_groups;
static const char *resctrl_root = "/sys/fs/resctrl";
static u32 interval_ms = 100;
static u32 min_cap = 1;
static u64 slice_us = 20000;
static bool assign_counters;
static bool verbose;
static u32 nr_cpus;
static volatile int exit_req;

static int libbpf_print_fn(enum libbpf_print_level level, const char *format, va_list args)
{
	if (level == LIBBPF_DEBUG && !verbose)
		return 0;
	return vfprintf(stderr, format, args);
}

static void sigint_handler(int sig)
{
	exit_req = 1;
}

static double now_sec(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static bool domain_match(const char *a, const char *b)
{
	const char *ua = strrchr(a, '_'), *ub = strrchr(b, '_');
	char *end;
	long ia, ib;

	if (!ua || !ub || ua - a != ub - b || strncasecmp(a, b, ua - a))
		return false;

	ia = strtol(ua + 1, &end, 10);
	if (*end || end == ua + 1)
		return false;
	ib = strtol(ub + 1, &end, 10);
	if (*end || end == ub + 1)
		return false;
	return ia == ib;
}

static struct group *find_or_add_group(const char *name)
{
	struct group *grp;
	struct stat st;
	char buf[PATH_MAX];
	u32 i;

	if (!strcmp(name, "/"))
		name = "";
	if (strstr(name, "mon_groups") || strchr(name, '/'))
		SCX_BUG("%s: only top level control groups can be managed", name);

	for (i = 0; i < nr_groups; i++)
		if (!strcmp(groups[i].name, name))
			return &groups[i];

	SCX_BUG_ON(nr_groups >= MBW_MAX_GROUPS, "too many groups");
	grp = &groups[nr_groups++];
	snprintf(grp->name, sizeof(grp->name), "%s", name);
	snprintf(grp->path, sizeof(grp->path), "%s/%s", resctrl_root, name);

	snprintf(buf, sizeof(buf), "%s/schemata", grp->path);
	if (stat(buf, &st))
		SCX_BUG("%s is not a resctrl control group", grp->path);
	snprintf(buf, sizeof(buf), "%s/mon_data", grp->path);
	if (stat(buf, &st))
		SCX_BUG("%s has no mon_data, is MBM supported?", grp->path);

	return grp;
}

static void parse_budget(char *arg)
{
	char *eq, *at, *end;
	struct group *grp;
	struct budget *b;
	double mibps;

	eq = strrchr(arg, '=');
	if (!eq)
		SCX_BUG("invalid budget '%s'", arg);
	*eq = '\0';

	mibps = strtod(eq + 1, &end);
	if (*end || end == eq + 1 || mibps <= 0)
		SCX_BUG("invalid bandwidth '%s'", eq + 1);

	at = strchr(arg, '@');
	if (at)
		*at = '\0';

	grp = find_or_add_group(arg);
	SCX_BUG_ON(grp->nr_budgets >= MAX_BUDGETS, "too many budgets for %s", arg);
	b = &grp->budgets[grp->nr_budgets++];
	b->limit = mibps * MIB;
	if (at) {
		if (!strrchr(at + 1, '_'))
			SCX_BUG("invalid domain '%s', expected e.g. NODE_02", at + 1);
		snprintf(b->domain, sizeof(b->domain), "%s", at + 1);
	}
}

static const char *grp_display_name(struct group *grp)
{
	return grp->name[0] ? grp->name : "/";
}

static void assign_group_counters(struct group *grp)
{
	static const char *const files[] = {
		"mbm_NODE_assignments", "mbm_L3_assignments",
	};
	static const char cmd[] = "mbm_total_bytes:*=e\n";
	char path[PATH_MAX];
	u32 i;
	int fd;

	for (i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		snprintf(path, sizeof(path), "%s/%s", grp->path, files[i]);
		fd = open(path, O_WRONLY);
		if (fd < 0)
			continue;
		if (write(fd, cmd, sizeof(cmd) - 1) != sizeof(cmd) - 1)
			fprintf(stderr, "%s: failed to assign counters (%s)\n",
				path, strerror(errno));
		close(fd);
	}
}

/* Returns the PARTID the scheduler sees for one of @grp's tasks, -1 if none. */
static s32 probe_group_partid(struct scx_mbw *skel, struct group *grp)
{
	int prog_fd = bpf_program__fd(skel->progs.probe_partid);
	char path[PATH_MAX], line[32];
	s32 partid = -1;
	FILE *f;
	int i;

	snprintf(path, sizeof(path), "%s/tasks", grp->path);
	f = fopen(path, "r");
	if (!f)
		return -1;

	for (i = 0; i < MAX_PROBES && fgets(line, sizeof(line), f); i++) {
		struct mbw_probe_args args = { .pid = atoi(line) };
		LIBBPF_OPTS(bpf_test_run_opts, opts,
			    .ctx_in = &args,
			    .ctx_size_in = sizeof(args));

		if (bpf_prog_test_run_opts(prog_fd, &opts))
			break;
		if (args.err == -EOPNOTSUPP)
			SCX_BUG("kernel has neither MPAM nor RDT task fields");
		if (!args.err) {
			partid = args.partid;
			break;
		}
	}

	fclose(f);
	return partid;
}

static void update_partid(struct scx_mbw *skel, struct group *grp, u32 gidx)
{
	s32 partid = probe_group_partid(skel, grp);
	u32 i;

	if (partid < 0 || partid == grp->partid)
		return;
	if (partid >= MBW_NR_PARTIDS) {
		fprintf(stderr, "%s: PARTID %d out of range\n",
			grp_display_name(grp), partid);
		return;
	}

	if (grp->partid >= 0) {
		for (i = 0; i < nr_groups; i++)
			if (i != gidx && groups[i].partid == grp->partid)
				break;
		if (i == nr_groups)
			skel->bss->partid_gidx[grp->partid] = 0;
	}

	if (verbose)
		printf("%s: PARTID %d\n", grp_display_name(grp), partid);
	grp->partid = partid;
	skel->bss->partid_gidx[partid] = gidx + 1;
}

static struct domain *find_or_add_domain(struct group *grp, const char *name)
{
	struct domain *dom;
	u32 i;

	for (i = 0; i < grp->nr_doms; i++)
		if (!strcmp(grp->doms[i].name, name))
			return &grp->doms[i];

	if (grp->nr_doms >= MAX_DOMAINS)
		return NULL;
	dom = &grp->doms[grp->nr_doms++];
	memset(dom, 0, sizeof(*dom));
	snprintf(dom->name, sizeof(dom->name), "%s", name);
	dom->bw = -1;
	return dom;
}

/* Reads mbm_total_bytes, which is "Unassigned" etc. if there is no value. */
static bool read_counter(struct group *grp, struct domain *dom, u64 *bytes)
{
	char path[PATH_MAX], buf[64], *end;
	ssize_t len;
	int fd;

	snprintf(path, sizeof(path), "%s/mon_data/mon_%s/mbm_total_bytes",
		 grp->path, dom->name);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return false;
	len = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (len <= 0)
		return false;
	buf[len] = '\0';

	*bytes = strtoull(buf, &end, 10);
	if (end != buf && (*end == '\n' || *end == '\0'))
		return true;

	if (!dom->warned) {
		buf[strcspn(buf, "\n")] = '\0';
		fprintf(stderr, "%s: mon_%s/mbm_total_bytes reads \"%s\"%s\n",
			grp_display_name(grp), dom->name, buf,
			strcmp(buf, "Unassigned") ? "" :
			", assign a counter with -a or mbm_*_assignments");
		dom->warned = true;
	}
	return false;
}

static void sample_group(struct group *grp, double dt)
{
	char path[PATH_MAX];
	struct dirent *ent;
	DIR *dir;
	u32 i, j;

	for (i = 0; i < grp->nr_doms; i++)
		grp->doms[i].seen = false;

	snprintf(path, sizeof(path), "%s/mon_data", grp->path);
	dir = opendir(path);
	if (dir) {
		while ((ent = readdir(dir))) {
			struct domain *dom;
			u64 bytes;

			if (strncmp(ent->d_name, "mon_", 4))
				continue;
			dom = find_or_add_domain(grp, ent->d_name + 4);
			if (!dom)
				continue;
			dom->seen = true;

			if (!read_counter(grp, dom, &bytes)) {
				dom->valid = false;
				dom->bw = -1;
				continue;
			}
			if (dom->valid && bytes >= dom->bytes && dt > 0) {
				double bw = (bytes - dom->bytes) / dt;

				/* EWMA, the weight of older samples halves every interval */
				dom->bw = dom->bw < 0 ? bw : (dom->bw + bw) / 2;
			} else {
				dom->bw = -1;
			}
			dom->bytes = bytes;
			dom->valid = true;
		}
		closedir(dir);
	}

	/* drop domains which went offline */
	for (i = 0, j = 0; i < grp->nr_doms; i++)
		if (grp->doms[i].seen)
			grp->doms[j++] = grp->doms[i];
	grp->nr_doms = j;

	grp->total_bw = 0;
	for (i = 0; i < grp->nr_doms; i++)
		if (grp->doms[i].bw >= 0)
			grp->total_bw += grp->doms[i].bw;

	grp->ratio = -1;
	for (i = 0; i < grp->nr_budgets; i++) {
		struct budget *b = &grp->budgets[i];
		double bw = -1;

		if (!b->domain[0]) {
			for (j = 0; j < grp->nr_doms; j++)
				if (grp->doms[j].bw >= 0)
					bw = grp->total_bw;
		} else {
			for (j = 0; j < grp->nr_doms; j++)
				if (domain_match(grp->doms[j].name, b->domain))
					bw = grp->doms[j].bw;
		}
		if (bw >= 0 && bw / b->limit > grp->ratio)
			grp->ratio = bw / b->limit;
	}
}

/*
 * Multiplicative decrease to the concurrency expected to meet the budget when
 * over budget, additive increase when under budget. Bandwidth of memory bound
 * tasks scales roughly with the number of CPUs running them.
 */
static void update_cap(struct group *grp)
{
	u32 cap = grp->cap;

	if (grp->ratio < 0)
		return;

	if (grp->ratio > 1 + BW_HYST) {
		double target = grp->conc / grp->ratio;

		cap = target < cap - 1 ? (u32)target : cap - 1;
		if (cap < min_cap)
			cap = min_cap;
	} else if (grp->ratio < 1 - BW_HYST && cap < nr_cpus) {
		u32 step = cap / 8 ? cap / 8 : 1;

		cap = cap + step < nr_cpus ? cap + step : nr_cpus;
	}

	grp->cap = cap;
}

static void read_stats(struct scx_mbw *skel, __u64 *stats)
{
	int nr_possible = libbpf_num_possible_cpus();
	__u64 cnts[nr_possible];
	u32 idx;

	memset(stats, 0, sizeof(stats[0]) * MBW_NR_STATS);

	for (idx = 0; idx < MBW_NR_STATS; idx++) {
		int cpu;

		if (bpf_map_lookup_elem(bpf_map__fd(skel->maps.stats), &idx, cnts))
			continue;
		for (cpu = 0; cpu < nr_possible; cpu++)
			stats[idx] += cnts[cpu];
	}
}

static void print_status(struct scx_mbw *skel)
{
	__u64 stats[MBW_NR_STATS];
	u32 i, j;

	read_stats(skel, stats);
	printf("local=%llu shared=%llu group=%llu throttled=%llu last_wait=%llu kick=%llu\n",
	       stats[MBW_STAT_LOCAL], stats[MBW_STAT_SHARED],
	       stats[MBW_STAT_GROUP], stats[MBW_STAT_THROTTLED],
	       stats[MBW_STAT_LAST_WAIT], stats[MBW_STAT_KICK]);

	for (i = 0; i < nr_groups; i++) {
		struct group *grp = &groups[i];

		printf("  %-16s partid=%-4d cap=%u/%u run=%d cpus=%.2f bw=%.1fMiB/s",
		       grp_display_name(grp), grp->partid, grp->cap, nr_cpus,
		       skel->bss->grp_nr_running[i], grp->conc,
		       grp->total_bw / MIB);
		if (grp->ratio >= 0)
			printf(" ratio=%.2f\n", grp->ratio);
		else
			printf(" ratio=-\n");

		if (!verbose)
			continue;
		for (j = 0; j < grp->nr_doms; j++) {
			if (grp->doms[j].bw >= 0)
				printf("    %-12s %.1fMiB/s\n", grp->doms[j].name,
				       grp->doms[j].bw / MIB);
			else
				printf("    %-12s -\n", grp->doms[j].name);
		}
	}
	fflush(stdout);
}

int main(int argc, char **argv)
{
	struct scx_mbw *skel;
	struct bpf_link *link;
	double last, now;
	u32 opt, i, tick;
	u64 ecode;

	libbpf_set_print(libbpf_print_fn);
	signal(SIGINT, sigint_handler);
	signal(SIGTERM, sigint_handler);

	while ((opt = getopt(argc, argv, "b:r:i:m:s:avh")) != -1) {
		switch (opt) {
		case 'b':
			parse_budget(optarg);
			break;
		case 'r':
			SCX_BUG_ON(nr_groups, "-r must precede -b");
			resctrl_root = optarg;
			break;
		case 'i':
			interval_ms = strtoul(optarg, NULL, 0);
			break;
		case 'm':
			min_cap = strtoul(optarg, NULL, 0);
			break;
		case 's':
			slice_us = strtoull(optarg, NULL, 0);
			break;
		case 'a':
			assign_counters = true;
			break;
		case 'v':
			verbose = true;
			break;
		default:
			fprintf(stderr, help_fmt, basename(argv[0]));
			return opt != 'h';
		}
	}

	if (!nr_groups) {
		fprintf(stderr, help_fmt, basename(argv[0]));
		return 1;
	}
	SCX_BUG_ON(!interval_ms || !slice_us, "interval and slice must be non-zero");

	nr_cpus = sysconf(_SC_NPROCESSORS_ONLN);
	if (!min_cap)
		min_cap = 1;
	if (min_cap > nr_cpus)
		min_cap = nr_cpus;

	if (assign_counters)
		for (i = 0; i < nr_groups; i++)
			assign_group_counters(&groups[i]);

restart:
	skel = SCX_OPS_OPEN(mbw_ops, scx_mbw);

	skel->rodata->slice_ns = slice_us * 1000;
	skel->rodata->nr_groups = nr_groups;

	SCX_OPS_LOAD(skel, mbw_ops, scx_mbw, uei);

	for (i = 0; i < nr_groups; i++) {
		groups[i].partid = -1;
		groups[i].cap = nr_cpus;
		groups[i].nr_doms = 0;
		groups[i].last_runtime_ns = 0;
		groups[i].ratio = -1;
		skel->bss->grp_cap[i] = nr_cpus;
		update_partid(skel, &groups[i], i);
		sample_group(&groups[i], 0);
	}

	link = SCX_OPS_ATTACH(skel, mbw_ops, scx_mbw);

	last = now_sec();
	tick = 0;
	while (!exit_req && !UEI_EXITED(skel, uei)) {
		double dt;

		usleep(interval_ms * 1000);
		now = now_sec();
		dt = now - last;
		last = now;

		for (i = 0; i < nr_groups; i++) {
			struct group *grp = &groups[i];
			u64 runtime = skel->bss->grp_runtime_ns[i];

			update_partid(skel, grp, i);
			sample_group(grp, dt);
			grp->conc = (runtime - grp->last_runtime_ns) / (dt * 1e9);
			grp->last_runtime_ns = runtime;
			update_cap(grp);
			skel->bss->grp_cap[i] = grp->cap;
		}

		if (++tick * interval_ms >= 1000) {
			print_status(skel);
			tick = 0;
		}
	}

	bpf_link__destroy(link);
	ecode = UEI_REPORT(skel, uei);
	scx_mbw__destroy(skel);

	if (UEI_ECODE_RESTART(ecode))
		goto restart;
	return 0;
}
