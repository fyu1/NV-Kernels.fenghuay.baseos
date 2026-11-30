/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __SCX_MBW_H
#define __SCX_MBW_H

enum {
	/* resctrl control groups the scheduler can throttle */
	MBW_MAX_GROUPS		= 64,
	/* MPAM PARTIDs are 16 bits, x86 CLOSIDs are much smaller */
	MBW_NR_PARTIDS		= 1 << 16,
	/* per-group DSQ ids are MBW_GROUP_DSQ_BASE + group index */
	MBW_SHARED_DSQ		= 0,
	MBW_GROUP_DSQ_BASE	= 1,
};

enum mbw_stat_idx {
	MBW_STAT_LOCAL,		/* direct dispatch to an idle CPU */
	MBW_STAT_SHARED,	/* queued on the shared DSQ */
	MBW_STAT_GROUP,		/* queued on a group DSQ */
	MBW_STAT_THROTTLED,	/* group DSQ skipped in dispatch, group at cap */
	MBW_STAT_LAST_WAIT,	/* last runnable task parked, group at cap */
	MBW_STAT_KICK,		/* idle CPU kicked for a group with spare cap */
	MBW_NR_STATS,
};

/* in/out arguments of the probe_partid syscall program */
struct mbw_probe_args {
	int		pid;
	int		err;
	unsigned int	partid;
	unsigned int	pad;
};

#endif /* __SCX_MBW_H */
