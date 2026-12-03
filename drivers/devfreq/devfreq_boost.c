// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2018-2019 Sultan Alsawaf <sultan@kerneltoast.com>.
 */

#define pr_fmt(fmt) "devfreq_boost: " fmt

#include <linux/devfreq_boost.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/pm_qos.h>
#include <linux/slab.h>

/*
 * Samsung's 3.10 Exynos bus devfreq drivers take their minimum frequency from
 * PM QoS classes (simple_exynos governor), so each boost is a PM QoS request
 * on the device's class instead of a write to devfreq->min_freq. Input boosts
 * and max boosts use separate requests; PM QoS keeps the larger one.
 *
 * The Mali GPU is not a devfreq device here; it gets the boost through its own
 * min clock lock slot (gpu_dvfs_input_boost_lock(), MHz), fed with the larger
 * of the input and max boost values.
 */
struct boost_dev {
	struct workqueue_struct *wq;
	struct pm_qos_request input_req;
	struct pm_qos_request max_req;
	int qos_class;
	bool is_gpu;
	struct mutex gpu_lock;
	unsigned int gpu_input_val;
	unsigned int gpu_max_val;
	struct work_struct input_boost;
	struct delayed_work input_unboost;
	struct work_struct max_boost;
	struct delayed_work max_unboost;
	unsigned int *boost_freq;
	unsigned int *max_boost_freq;
	unsigned long max_boost_expires;
	unsigned long max_boost_jiffies;
	spinlock_t lock;
};

struct df_boost_drv {
	struct boost_dev devices[DEVFREQ_MAX];
	struct notifier_block fb_notif;
	bool screen_awake;
};

static struct df_boost_drv *df_boost_drv_g __read_mostly;

/*
 * Runtime tunables, /sys/module/devfreq_boost/parameters/. The Kconfig values
 * are only the boot defaults. Frequencies are in kHz; 0 disables that boost.
 */
static bool enabled __read_mostly = true;
static unsigned int input_boost_ms __read_mostly =
	CONFIG_DEVFREQ_INPUT_BOOST_DURATION_MS;
static unsigned int wake_boost_ms __read_mostly =
	CONFIG_DEVFREQ_WAKE_BOOST_DURATION_MS;
static unsigned int mif_boost_freq __read_mostly =
	CONFIG_DEVFREQ_EXYNOS_MIF_BOOST_FREQ;
static unsigned int mif_max_boost_freq __read_mostly =
	CONFIG_DEVFREQ_EXYNOS_MIF_MAX_BOOST_FREQ;
static unsigned int int_boost_freq __read_mostly =
	CONFIG_DEVFREQ_EXYNOS_INT_BOOST_FREQ;
static unsigned int int_max_boost_freq __read_mostly =
	CONFIG_DEVFREQ_EXYNOS_INT_MAX_BOOST_FREQ;

module_param(input_boost_ms, uint, 0644);
module_param(wake_boost_ms, uint, 0644);
module_param(mif_boost_freq, uint, 0644);
module_param(mif_max_boost_freq, uint, 0644);
module_param(int_boost_freq, uint, 0644);
module_param(int_max_boost_freq, uint, 0644);

/* GPU boosts are in MHz (like dvfs_min_lock) and off by default */
static unsigned int gpu_boost_mhz __read_mostly;
static unsigned int gpu_max_boost_mhz __read_mostly;

module_param(gpu_boost_mhz, uint, 0644);
module_param(gpu_max_boost_mhz, uint, 0644);

int __weak gpu_dvfs_input_boost_lock(int clock)
{
	return -ENODEV;
}

void __weak gpu_dvfs_touch_boost_kick(void)
{
}

void __weak gpu_dvfs_touch_boost_cancel(void)
{
}

static void boost_dev_set(struct boost_dev *b, bool max_boost,
			  unsigned int freq)
{
	if (b->is_gpu) {
		unsigned int old;

		mutex_lock(&b->gpu_lock);
		old = max(b->gpu_input_val, b->gpu_max_val);
		if (max_boost)
			b->gpu_max_val = freq;
		else
			b->gpu_input_val = freq;
		freq = max(b->gpu_input_val, b->gpu_max_val);
		if (freq != old)
			gpu_dvfs_input_boost_lock(freq);
		mutex_unlock(&b->gpu_lock);
		return;
	}

	pm_qos_update_request(max_boost ? &b->max_req : &b->input_req, freq);
}

static void __devfreq_boost_kick(struct boost_dev *b)
{
	if (!enabled || !ACCESS_ONCE(*b->boost_freq) ||
	    !ACCESS_ONCE(input_boost_ms))
		return;

	queue_work(b->wq, &b->input_boost);
}

void devfreq_boost_kick(enum df_device device)
{
	struct df_boost_drv *d = df_boost_drv_g;

	if (!d)
		return;

	if (!d->screen_awake)
		return;

	__devfreq_boost_kick(d->devices + device);
}

static void __devfreq_boost_kick_max(struct boost_dev *b,
				     unsigned int duration_ms)
{
	unsigned long flags, new_expires;

	if (!enabled || !ACCESS_ONCE(*b->max_boost_freq) || !duration_ms)
		return;

	spin_lock_irqsave(&b->lock, flags);
	new_expires = jiffies + b->max_boost_jiffies;
	if (time_after(b->max_boost_expires, new_expires)) {
		spin_unlock_irqrestore(&b->lock, flags);
		return;
	}
	b->max_boost_expires = new_expires;
	b->max_boost_jiffies = msecs_to_jiffies(duration_ms);
	spin_unlock_irqrestore(&b->lock, flags);

	queue_work(b->wq, &b->max_boost);
}

void devfreq_boost_kick_max(enum df_device device, unsigned int duration_ms)
{
	struct df_boost_drv *d = df_boost_drv_g;

	if (!d)
		return;

	if (!d->screen_awake)
		return;

	__devfreq_boost_kick_max(d->devices + device, duration_ms);
}

static void devfreq_unboost_all(struct df_boost_drv *d)
{
	int i;

	gpu_dvfs_touch_boost_cancel();

	for (i = 0; i < DEVFREQ_MAX; i++) {
		struct boost_dev *b = d->devices + i;

		cancel_work_sync(&b->max_boost);
		cancel_delayed_work_sync(&b->max_unboost);
		cancel_work_sync(&b->input_boost);
		cancel_delayed_work_sync(&b->input_unboost);

		boost_dev_set(b, true, 0);
		boost_dev_set(b, false, 0);
	}
}

static void devfreq_input_boost(struct work_struct *work)
{
	struct boost_dev *b = container_of(work, typeof(*b), input_boost);

	if (!cancel_delayed_work_sync(&b->input_unboost)) {
		/* Max freq caps (thermal, sysfs) still apply to PM QoS minimums */
		boost_dev_set(b, false, ACCESS_ONCE(*b->boost_freq));
	}

	queue_delayed_work(b->wq, &b->input_unboost,
		msecs_to_jiffies(ACCESS_ONCE(input_boost_ms)));
}

static void devfreq_input_unboost(struct work_struct *work)
{
	struct boost_dev *b = container_of(to_delayed_work(work),
					   typeof(*b), input_unboost);

	boost_dev_set(b, false, 0);
}

static void devfreq_max_boost(struct work_struct *work)
{
	struct boost_dev *b = container_of(work, typeof(*b), max_boost);
	unsigned long boost_jiffies, flags;

	if (!cancel_delayed_work_sync(&b->max_unboost)) {
		boost_dev_set(b, true, ACCESS_ONCE(*b->max_boost_freq));
	}

	spin_lock_irqsave(&b->lock, flags);
	boost_jiffies = b->max_boost_jiffies;
	spin_unlock_irqrestore(&b->lock, flags);

	queue_delayed_work(b->wq, &b->max_unboost, boost_jiffies);
}

static void devfreq_max_unboost(struct work_struct *work)
{
	struct boost_dev *b = container_of(to_delayed_work(work),
					   typeof(*b), max_unboost);

	boost_dev_set(b, true, 0);
}

static int fb_notifier_cb(struct notifier_block *nb,
			  unsigned long action, void *data)
{
	struct df_boost_drv *d = container_of(nb, typeof(*d), fb_notif);
	struct fb_event *evdata = data;
	int *blank = evdata->data;

	/* Parse framebuffer blank events as soon as they occur */
	if (action != FB_EARLY_EVENT_BLANK)
		return NOTIFY_OK;

	/* Boost when the screen turns on and unboost when it turns off */
	d->screen_awake = *blank == FB_BLANK_UNBLANK;
	if (d->screen_awake) {
		int i;

		for (i = 0; i < DEVFREQ_MAX; i++)
			__devfreq_boost_kick_max(d->devices + i,
				ACCESS_ONCE(wake_boost_ms));
	} else {
		devfreq_unboost_all(d);
	}

	return NOTIFY_OK;
}

static void devfreq_boost_input_event(struct input_handle *handle,
				      unsigned int type, unsigned int code,
				      int value)
{
	struct df_boost_drv *d = handle->handler->private;
	int i;

	if (!d->screen_awake)
		return;

	/* GPU soft touch floor (independent of gpu_boost_mhz), one per packet */
	if (enabled && type == EV_SYN && code == SYN_REPORT)
		gpu_dvfs_touch_boost_kick();

	for (i = 0; i < DEVFREQ_MAX; i++)
		__devfreq_boost_kick(d->devices + i);
}

static int devfreq_boost_input_connect(struct input_handler *handler,
				       struct input_dev *dev,
				       const struct input_device_id *id)
{
	struct input_handle *handle;
	int ret;

	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle)
		return -ENOMEM;

	handle->dev = dev;
	handle->handler = handler;
	handle->name = "devfreq_boost_handle";

	ret = input_register_handle(handle);
	if (ret)
		goto free_handle;

	ret = input_open_device(handle);
	if (ret)
		goto unregister_handle;

	return 0;

unregister_handle:
	input_unregister_handle(handle);
free_handle:
	kfree(handle);
	return ret;
}

static void devfreq_boost_input_disconnect(struct input_handle *handle)
{
	input_close_device(handle);
	input_unregister_handle(handle);
	kfree(handle);
}

static const struct input_device_id devfreq_boost_ids[] = {
	/* Multi-touch touchscreen */
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT |
			INPUT_DEVICE_ID_MATCH_ABSBIT,
		.evbit = { BIT_MASK(EV_ABS) },
		.absbit = { [BIT_WORD(ABS_MT_POSITION_X)] =
			BIT_MASK(ABS_MT_POSITION_X) |
			BIT_MASK(ABS_MT_POSITION_Y) }
	},
	/* Touchpad */
	{
		.flags = INPUT_DEVICE_ID_MATCH_KEYBIT |
			INPUT_DEVICE_ID_MATCH_ABSBIT,
		.keybit = { [BIT_WORD(BTN_TOUCH)] = BIT_MASK(BTN_TOUCH) },
		.absbit = { [BIT_WORD(ABS_X)] =
			BIT_MASK(ABS_X) | BIT_MASK(ABS_Y) }
	},
	/* Keypad */
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT,
		.evbit = { BIT_MASK(EV_KEY) }
	},
	{ }
};

static struct input_handler devfreq_boost_input_handler = {
	.event		= devfreq_boost_input_event,
	.connect	= devfreq_boost_input_connect,
	.disconnect	= devfreq_boost_input_disconnect,
	.name		= "devfreq_boost_handler",
	.id_table	= devfreq_boost_ids
};

static int enabled_set(const char *val, const struct kernel_param *kp)
{
	struct df_boost_drv *d = df_boost_drv_g;
	int ret;

	ret = param_set_bool(val, kp);
	if (ret || !d)
		return ret;

	/* Drop any boost in effect right away when disabled */
	if (!enabled)
		devfreq_unboost_all(d);

	return 0;
}

static struct kernel_param_ops enabled_ops = {
	.set = enabled_set,
	.get = param_get_bool,
};
module_param_cb(enabled, &enabled_ops, &enabled, 0644);

static int __init devfreq_boost_init(void)
{
	struct df_boost_drv *d;
	struct workqueue_struct *wq;
	int i, ret;

	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;

	wq = alloc_workqueue("devfreq_boost_wq", WQ_HIGHPRI, 0);
	if (!wq) {
		ret = -ENOMEM;
		goto free_d;
	}

	for (i = 0; i < DEVFREQ_MAX; i++) {
		struct boost_dev *b = d->devices + i;

		b->wq = wq;
		spin_lock_init(&b->lock);
		INIT_WORK(&b->input_boost, devfreq_input_boost);
		INIT_DELAYED_WORK(&b->input_unboost, devfreq_input_unboost);
		INIT_WORK(&b->max_boost, devfreq_max_boost);
		INIT_DELAYED_WORK(&b->max_unboost, devfreq_max_unboost);
	}

	d->devices[DEVFREQ_EXYNOS_MIF].qos_class = PM_QOS_BUS_THROUGHPUT;
	d->devices[DEVFREQ_EXYNOS_MIF].boost_freq = &mif_boost_freq;
	d->devices[DEVFREQ_EXYNOS_MIF].max_boost_freq = &mif_max_boost_freq;
	d->devices[DEVFREQ_EXYNOS_INT].qos_class = PM_QOS_DEVICE_THROUGHPUT;
	d->devices[DEVFREQ_EXYNOS_INT].boost_freq = &int_boost_freq;
	d->devices[DEVFREQ_EXYNOS_INT].max_boost_freq = &int_max_boost_freq;
	d->devices[DEVFREQ_EXYNOS_GPU].is_gpu = true;
	mutex_init(&d->devices[DEVFREQ_EXYNOS_GPU].gpu_lock);
	d->devices[DEVFREQ_EXYNOS_GPU].boost_freq = &gpu_boost_mhz;
	d->devices[DEVFREQ_EXYNOS_GPU].max_boost_freq = &gpu_max_boost_mhz;

	for (i = 0; i < DEVFREQ_MAX; i++) {
		struct boost_dev *b = d->devices + i;

		if (b->is_gpu)
			continue;

		pm_qos_add_request(&b->input_req, b->qos_class, 0);
		pm_qos_add_request(&b->max_req, b->qos_class, 0);
	}

	/*
	 * The panel is already on at boot and the first unblank event can come
	 * late, so start out awake like cpu_input_boost does.
	 */
	d->screen_awake = true;

	devfreq_boost_input_handler.private = d;
	ret = input_register_handler(&devfreq_boost_input_handler);
	if (ret) {
		pr_err("Failed to register input handler, err: %d\n", ret);
		goto remove_qos;
	}

	d->fb_notif.notifier_call = fb_notifier_cb;
	d->fb_notif.priority = INT_MAX;
	ret = fb_register_client(&d->fb_notif);
	if (ret) {
		pr_err("Failed to register fb notifier, err: %d\n", ret);
		goto unregister_handler;
	}

	df_boost_drv_g = d;

	return 0;

unregister_handler:
	input_unregister_handler(&devfreq_boost_input_handler);
remove_qos:
	for (i = 0; i < DEVFREQ_MAX; i++) {
		if (d->devices[i].is_gpu)
			continue;

		pm_qos_remove_request(&d->devices[i].max_req);
		pm_qos_remove_request(&d->devices[i].input_req);
	}
	destroy_workqueue(wq);
free_d:
	kfree(d);
	return ret;
}
subsys_initcall(devfreq_boost_init);
