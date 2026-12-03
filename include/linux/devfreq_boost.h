/* SPDX-License-Identifier: GPL-2.0
 *
 * Copyright (C) 2018-2019 Sultan Alsawaf <sultan@kerneltoast.com>.
 */
#ifndef _DEVFREQ_BOOST_H_
#define _DEVFREQ_BOOST_H_

#include <linux/devfreq.h>

enum df_device {
	DEVFREQ_EXYNOS_MIF,
	DEVFREQ_EXYNOS_INT,
	DEVFREQ_EXYNOS_GPU,
	DEVFREQ_MAX
};

/*
 * GPU min clock (MHz) for the input boost, 0 releases it. Implemented by the
 * Exynos Mali platform code; devfreq_boost has a weak fallback for GPU
 * drivers that lack it.
 */
int gpu_dvfs_input_boost_lock(int clock);

#ifdef CONFIG_DEVFREQ_BOOST
void devfreq_boost_kick(enum df_device device);
void devfreq_boost_kick_max(enum df_device device, unsigned int duration_ms);
#else
static inline
void devfreq_boost_kick(enum df_device device)
{
}
static inline
void devfreq_boost_kick_max(enum df_device device, unsigned int duration_ms)
{
}
#endif

#endif /* _DEVFREQ_BOOST_H_ */
