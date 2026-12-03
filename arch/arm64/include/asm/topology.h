/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __ASM_TOPOLOGY_H
#define __ASM_TOPOLOGY_H

#ifdef CONFIG_SMP

#include <linux/cpumask.h>

void init_cpu_capacity(void);

struct sched_domain;
#include <linux/arch_topology.h>

/*
 * Replace task scheduler's default cpu-invariant accounting: CPU original
 * capacity = per-cpu cpu_scale of drivers/base/arch_topology.c, set by
 * arch/arm64/kernel/topology.c
 */
#define arch_scale_cpu_capacity topology_get_cpu_scale

/* big/LITTLE CPU sets from the device tree, valid after init_cpu_topology() */
const struct cpumask *arch_fast_cpu_mask(void);
const struct cpumask *arch_slow_cpu_mask(void);

#endif /* CONFIG_SMP */

#include <linux/arch_topology.h>

/* Replace task scheduler's default frequency-invariant accounting */
#define arch_set_freq_scale topology_set_freq_scale
#define arch_scale_freq_capacity topology_get_freq_scale
#define arch_scale_freq_invariant topology_scale_freq_invariant

/* Enable topology flag updates */
#define arch_update_cpu_topology topology_update_cpu_topology

/* Replace task scheduler's default thermal pressure API */
#define arch_scale_thermal_pressure topology_get_thermal_pressure
#define arch_set_thermal_pressure   topology_set_thermal_pressure

#include <asm-generic/topology.h>

#endif /* _ASM_ARM_TOPOLOGY_H */
