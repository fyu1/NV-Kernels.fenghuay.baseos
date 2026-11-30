/* SPDX-License-Identifier: GPL-2.0 */
/*
 * A memory bandwidth aware scheduler driven by MPAM MBWU monitors.
 *
 * MPAM labels memory traffic with the PARTID of the resctrl control group a
 * task belongs to. MBW_MAX can cap a PARTID's bandwidth at an MSC, but the CPUs
 * keep running the bandwidth hungry tasks, which then mostly stall on memory
 * while other work waits for those CPUs. This scheduler closes the loop on the
 * CPU side: userspace samples each managed group's mbm_total_bytes for every
 * monitoring domain (mon_NODE_XX for a memory MSC, including CPU-less NUMA
 * nodes, or mon_L3_XX for an L3 MSC) and compares the bandwidth against a
 * budget. It turns the result into a concurrency cap, the number of CPUs the
 * group may occupy at once, which is enforced here.
 *
 * - Tasks are classified by the PARTID in their MPAM0_EL1 value, read from
 *   thread_info->mpam_partid_pmg. On x86 the RDT CLOSID in task_struct is used
 *   instead. Userspace maps PARTIDs of managed groups to group indexes with
 *   the probe_partid syscall program. Kernel threads are never throttled.
 *
 * - Unmanaged tasks share one vtime DSQ. Each managed group has its own vtime
 *   DSQ. ops.dispatch() picks the lowest vtime head among the shared DSQ and
 *   the group DSQs whose number of running tasks is below the group's cap.
 *
 * - Throttling is not work conserving on purpose: memory bandwidth, not CPU
 *   time, is the contended resource, so a group at its cap waits even if CPUs
 *   are idle. %SCX_OPS_ENQ_LAST keeps a capped task from running on just
 *   because it is the last runnable task on its CPU. A timer kicks idle CPUs
 *   when a group with queued tasks has spare cap again.
 *
 * Copyright (c) 2026 NVIDIA Corporation.
 */
#include <scx/common.bpf.h>
#include "scx_mbw.h"

char _license[] SEC("license") = "GPL";

#define KICK_INTV_NS	(1000 * 1000)

const volatile u64 slice_ns;
const volatile u32 nr_groups;

/* written by userspace: 0 for unmanaged PARTIDs, group index + 1 otherwise */
u8 partid_gidx[MBW_NR_PARTIDS];
/* written by userspace: max number of tasks of a group running at once */
u32 grp_cap[MBW_MAX_GROUPS];

/* read by userspace */
s32 grp_nr_running[MBW_MAX_GROUPS];
u64 grp_runtime_ns[MBW_MAX_GROUPS];

static u64 vtime_now;
UEI_DEFINE(uei);

struct mbw_task_ctx {
	u64	started_at;
	s32	run_gidx;	/* group charged while running, -1 if none */
};

struct {
	__uint(type, BPF_MAP_TYPE_TASK_STORAGE);
	__uint(map_flags, BPF_F_NO_PREALLOC);
	__type(key, int);
	__type(value, struct mbw_task_ctx);
} task_ctx SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(key_size, sizeof(u32));
	__uint(value_size, sizeof(u64));
	__uint(max_entries, MBW_NR_STATS);
} stats SEC(".maps");

struct kick_timer {
	struct bpf_timer timer;
};

struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(max_entries, 1);
	__type(key, u32);
	__type(value, struct kick_timer);
} kick_timer SEC(".maps");

/* arm64 MPAM: MPAM0_EL1 value of the task, PARTID_D in bits 31:16 */
struct thread_info___mpam {
	u64 mpam_partid_pmg;
} __attribute__((preserve_access_index));

struct task_struct___mpam {
	struct thread_info___mpam thread_info;
} __attribute__((preserve_access_index));

/* x86 RDT */
struct task_struct___rdt {
	u32 closid;
} __attribute__((preserve_access_index));

static void stat_inc(u32 idx)
{
	u64 *cnt_p = bpf_map_lookup_elem(&stats, &idx);
	if (cnt_p)
		(*cnt_p)++;
}

static bool task_partid(struct task_struct *p, u32 *partid)
{
	struct task_struct___mpam *mp = (void *)p;
	struct task_struct___rdt *rp = (void *)p;

	if (bpf_core_field_exists(mp->thread_info.mpam_partid_pmg)) {
		u64 regval = BPF_CORE_READ(mp, thread_info.mpam_partid_pmg);

		*partid = (regval >> 16) & 0xffff;
		return true;
	}
	if (bpf_core_field_exists(rp->closid)) {
		*partid = BPF_CORE_READ(rp, closid);
		return true;
	}
	return false;
}

static s32 task_gidx(struct task_struct *p)
{
	u32 partid;
	u8 idx;

	if (p->flags & PF_KTHREAD)
		return -1;
	if (!task_partid(p, &partid))
		return -1;

	idx = partid_gidx[partid & (MBW_NR_PARTIDS - 1)];
	if (!idx || idx > nr_groups || idx > MBW_MAX_GROUPS)
		return -1;
	return idx - 1;
}

/*
 * @adj is subtracted from the running count, so a running task's own slot can
 * be offered to its siblings when it is about to be switched out.
 */
static bool group_has_slot(s32 gidx, s32 adj)
{
	s32 *nr_running = ARRAY_ELEM_PTR(grp_nr_running, gidx, MBW_MAX_GROUPS);
	u32 *cap = ARRAY_ELEM_PTR(grp_cap, gidx, MBW_MAX_GROUPS);

	if (!nr_running || !cap)
		return true;
	return READ_ONCE(*nr_running) - adj < (s32)READ_ONCE(*cap);
}

static struct mbw_task_ctx *lookup_task_ctx(struct task_struct *p)
{
	return bpf_task_storage_get(&task_ctx, p, 0, 0);
}

s32 BPF_STRUCT_OPS(mbw_select_cpu, struct task_struct *p, s32 prev_cpu, u64 wake_flags)
{
	bool is_idle = false;
	s32 cpu, gidx;

	cpu = scx_bpf_select_cpu_dfl(p, prev_cpu, wake_flags, &is_idle);
	if (!is_idle)
		return cpu;

	gidx = task_gidx(p);
	if (gidx >= 0 && !group_has_slot(gidx, 0))
		return cpu;

	stat_inc(MBW_STAT_LOCAL);
	scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, slice_ns, 0);
	return cpu;
}

void BPF_STRUCT_OPS(mbw_enqueue, struct task_struct *p, u64 enq_flags)
{
	s32 gidx = task_gidx(p);
	u64 vtime = p->scx.dsq_vtime;

	/*
	 * %SCX_ENQ_LAST means dispatch found nothing else for this CPU. Keep
	 * running @p unless its group is at its cap. The CPU has already picked
	 * idle and the resched from the local insertion is cleared after the
	 * pick, so kick the CPU to make it pick up @p.
	 */
	if (enq_flags & SCX_ENQ_LAST) {
		if (gidx < 0 || group_has_slot(gidx, 0)) {
			scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, slice_ns, enq_flags);
			scx_bpf_kick_cpu(scx_bpf_task_cpu(p), 0);
			return;
		}
		stat_inc(MBW_STAT_LAST_WAIT);
	}

	/* Limit the budget an idling task can accumulate to one slice. */
	if (time_before(vtime, vtime_now - slice_ns))
		vtime = vtime_now - slice_ns;

	if (gidx < 0) {
		stat_inc(MBW_STAT_SHARED);
		scx_bpf_dsq_insert_vtime(p, MBW_SHARED_DSQ, slice_ns, vtime,
					 enq_flags);
	} else {
		stat_inc(MBW_STAT_GROUP);
		scx_bpf_dsq_insert_vtime(p, MBW_GROUP_DSQ_BASE + gidx, slice_ns,
					 vtime, enq_flags);
	}
}

void BPF_STRUCT_OPS(mbw_dispatch, s32 cpu, struct task_struct *prev)
{
	u64 best_dsq = MBW_SHARED_DSQ, best_vtime = 0;
	struct mbw_task_ctx *tctx;
	struct task_struct *p;
	s32 prev_gidx = -1;
	bool found = false;
	u32 gidx;

	/* @prev still holds a slot of its group until ops.stopping() */
	if (prev && (prev->scx.flags & SCX_TASK_QUEUED)) {
		tctx = lookup_task_ctx(prev);
		if (tctx)
			prev_gidx = tctx->run_gidx;
	}

	p = __COMPAT_scx_bpf_dsq_peek(MBW_SHARED_DSQ);
	if (p) {
		best_vtime = p->scx.dsq_vtime;
		found = true;
	}

	bpf_for(gidx, 0, nr_groups) {
		u64 dsq_id = MBW_GROUP_DSQ_BASE + gidx;

		if (!group_has_slot(gidx, gidx == prev_gidx)) {
			if (scx_bpf_dsq_nr_queued(dsq_id))
				stat_inc(MBW_STAT_THROTTLED);
			continue;
		}

		p = __COMPAT_scx_bpf_dsq_peek(dsq_id);
		if (!p)
			continue;
		if (!found || time_before(p->scx.dsq_vtime, best_vtime)) {
			best_vtime = p->scx.dsq_vtime;
			best_dsq = dsq_id;
			found = true;
		}
	}

	if (!found)
		return;
	if (scx_bpf_dsq_move_to_local(best_dsq, 0))
		return;

	/*
	 * Lost a race with another CPU, or no task in @best_dsq can run on this
	 * CPU. Fall back to the first eligible DSQ that yields a task.
	 */
	if (best_dsq != MBW_SHARED_DSQ &&
	    scx_bpf_dsq_move_to_local(MBW_SHARED_DSQ, 0))
		return;

	bpf_for(gidx, 0, nr_groups) {
		u64 dsq_id = MBW_GROUP_DSQ_BASE + gidx;

		if (dsq_id == best_dsq || !group_has_slot(gidx, gidx == prev_gidx))
			continue;
		if (scx_bpf_dsq_move_to_local(dsq_id, 0))
			return;
	}
}

void BPF_STRUCT_OPS(mbw_running, struct task_struct *p)
{
	struct mbw_task_ctx *tctx;
	s32 gidx, *nr_running;

	/*
	 * Global vtime always progresses forward as tasks start executing. The
	 * update is racy but any error is temporary.
	 */
	if (time_before(vtime_now, p->scx.dsq_vtime))
		vtime_now = p->scx.dsq_vtime;

	tctx = lookup_task_ctx(p);
	if (!tctx)
		return;

	gidx = task_gidx(p);
	nr_running = ARRAY_ELEM_PTR(grp_nr_running, gidx, MBW_MAX_GROUPS);
	if (gidx < 0 || !nr_running) {
		tctx->run_gidx = -1;
		return;
	}

	tctx->run_gidx = gidx;
	tctx->started_at = bpf_ktime_get_ns();
	__sync_fetch_and_add(nr_running, 1);
}

void BPF_STRUCT_OPS(mbw_stopping, struct task_struct *p, bool runnable)
{
	struct mbw_task_ctx *tctx;
	s32 gidx, *nr_running;
	u64 *runtime, delta;

	/*
	 * Scale the execution time by the inverse of the weight and charge.
	 * A yielding task is treated as if it consumed its whole slice.
	 */
	delta = scale_by_task_weight_inverse(p, slice_ns - p->scx.slice);
	scx_bpf_task_set_dsq_vtime(p, p->scx.dsq_vtime + delta);

	tctx = lookup_task_ctx(p);
	if (!tctx || tctx->run_gidx < 0)
		return;

	/* release the slot of the group charged in ops.running() */
	gidx = tctx->run_gidx;
	tctx->run_gidx = -1;

	nr_running = ARRAY_ELEM_PTR(grp_nr_running, gidx, MBW_MAX_GROUPS);
	runtime = ARRAY_ELEM_PTR(grp_runtime_ns, gidx, MBW_MAX_GROUPS);
	if (!nr_running || !runtime)
		return;

	__sync_fetch_and_add(runtime, bpf_ktime_get_ns() - tctx->started_at);
	__sync_fetch_and_sub(nr_running, 1);
}

void BPF_STRUCT_OPS(mbw_enable, struct task_struct *p)
{
	scx_bpf_task_set_dsq_vtime(p, vtime_now);
}

s32 BPF_STRUCT_OPS(mbw_init_task, struct task_struct *p,
		   struct scx_init_task_args *args)
{
	struct mbw_task_ctx *tctx;

	tctx = bpf_task_storage_get(&task_ctx, p, 0,
				    BPF_LOCAL_STORAGE_GET_F_CREATE);
	if (!tctx)
		return -ENOMEM;

	tctx->run_gidx = -1;
	return 0;
}

static void kick_idle_cpu(struct task_struct *p)
{
	s32 cpu;

	cpu = scx_bpf_pick_idle_cpu(p->cpus_ptr, 0);
	if (cpu >= 0) {
		scx_bpf_kick_cpu(cpu, SCX_KICK_IDLE);
		stat_inc(MBW_STAT_KICK);
	}
}

/*
 * A CPU only dispatches when it is kicked or switches tasks. When a group gains
 * spare cap, because a task stopped elsewhere or userspace raised the cap, its
 * queued tasks may otherwise wait while CPUs sit idle.
 */
static int kick_timerfn(void *map, int *key, struct bpf_timer *timer)
{
	struct task_struct *p;
	u32 gidx;

	if (scx_bpf_dsq_nr_queued(MBW_SHARED_DSQ)) {
		p = __COMPAT_scx_bpf_dsq_peek(MBW_SHARED_DSQ);
		if (p)
			kick_idle_cpu(p);
	}

	bpf_for(gidx, 0, nr_groups) {
		u64 dsq_id = MBW_GROUP_DSQ_BASE + gidx;
		s32 *nr_running = ARRAY_ELEM_PTR(grp_nr_running, gidx, MBW_MAX_GROUPS);
		u32 *cap = ARRAY_ELEM_PTR(grp_cap, gidx, MBW_MAX_GROUPS);
		s32 spare;

		if (!nr_running || !cap)
			break;

		spare = (s32)READ_ONCE(*cap) - READ_ONCE(*nr_running);
		if (spare <= 0 || !scx_bpf_dsq_nr_queued(dsq_id))
			continue;

		bpf_for_each(scx_dsq, p, dsq_id, 0) {
			kick_idle_cpu(p);
			if (--spare <= 0)
				break;
		}
	}

	bpf_timer_start(timer, KICK_INTV_NS, 0);
	return 0;
}

s32 BPF_STRUCT_OPS_SLEEPABLE(mbw_init)
{
	struct bpf_timer *timer;
	u32 key = 0, gidx;
	s32 ret;

	ret = scx_bpf_create_dsq(MBW_SHARED_DSQ, -1);
	if (ret) {
		scx_bpf_error("failed to create DSQ %d (%d)", MBW_SHARED_DSQ, ret);
		return ret;
	}

	bpf_for(gidx, 0, nr_groups) {
		ret = scx_bpf_create_dsq(MBW_GROUP_DSQ_BASE + gidx, -1);
		if (ret) {
			scx_bpf_error("failed to create DSQ %d (%d)",
				      MBW_GROUP_DSQ_BASE + gidx, ret);
			return ret;
		}
	}

	timer = bpf_map_lookup_elem(&kick_timer, &key);
	if (!timer)
		return -ESRCH;
	bpf_timer_init(timer, &kick_timer, CLOCK_MONOTONIC);
	bpf_timer_set_callback(timer, kick_timerfn);
	return bpf_timer_start(timer, KICK_INTV_NS, 0);
}

void BPF_STRUCT_OPS(mbw_exit, struct scx_exit_info *ei)
{
	UEI_RECORD(uei, ei);
}

/*
 * Report the PARTID (or x86 CLOSID) the scheduler sees for @args->pid, so
 * userspace can map a resctrl group to the value used for classification.
 */
SEC("syscall")
int probe_partid(struct mbw_probe_args *args)
{
	struct task_struct *p;
	u32 partid;

	p = bpf_task_from_pid(args->pid);
	if (!p) {
		args->err = -ESRCH;
		return 0;
	}

	if (task_partid(p, &partid)) {
		args->partid = partid;
		args->err = 0;
	} else {
		args->err = -EOPNOTSUPP;
	}

	bpf_task_release(p);
	return 0;
}

SCX_OPS_DEFINE(mbw_ops,
	       .select_cpu		= (void *)mbw_select_cpu,
	       .enqueue			= (void *)mbw_enqueue,
	       .dispatch		= (void *)mbw_dispatch,
	       .running			= (void *)mbw_running,
	       .stopping		= (void *)mbw_stopping,
	       .enable			= (void *)mbw_enable,
	       .init_task		= (void *)mbw_init_task,
	       .init			= (void *)mbw_init,
	       .exit			= (void *)mbw_exit,
	       .flags			= SCX_OPS_ENQ_LAST,
	       .name			= "mbw");
