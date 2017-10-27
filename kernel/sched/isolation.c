/*
 *  Housekeeping management. Manage the targets for routine code that can run on
 *  any CPU: unbound workqueues, timers, kthreads and any offloadable work.
 *
 * Copyright (C) 2017 Red Hat, Inc., Frederic Weisbecker
 *
 */

#include <linux/sched/isolation.h>
#include <linux/tick.h>
#include <linux/init.h>
#include <linux/kernel.h>

cpumask_var_t housekeeping_mask;

void __init housekeeping_init(void)
{
	int cpu;

	if (!tick_nohz_full_enabled())
		return;

	if (!zalloc_cpumask_var(&housekeeping_mask, GFP_KERNEL)) {
		WARN(1, "NO_HZ: Can't allocate not-full dynticks cpumask\n");
		have_nohz_full_mask = false;
		return;
	}

	/* 3.10: the nohz_full mask is private to tick-sched.c */
	for_each_possible_cpu(cpu)
		if (!tick_nohz_full_cpu(cpu))
			cpumask_set_cpu(cpu, housekeeping_mask);

	/* We need at least one CPU to handle housekeeping work */
	WARN_ON_ONCE(cpumask_empty(housekeeping_mask));
}
