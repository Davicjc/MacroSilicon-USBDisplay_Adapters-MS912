/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Lets the driver, written for Linux 6.17 and later, build on the older
 * kernels Ubuntu 24.04 ships (from 6.8).
 */

#ifndef MS912X_COMPAT_H
#define MS912X_COMPAT_H

#include <linux/err.h>
#include <linux/timer.h>
#include <linux/version.h>
#include <linux/workqueue.h>

#include <drm/drm_managed.h>

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
#include <linux/unaligned.h>
#else
#include <asm/unaligned.h>
#endif

#ifndef timer_container_of
#define timer_container_of(var, callback_timer, timer_fieldname) \
	from_timer(var, callback_timer, timer_fieldname)
#endif

#ifndef drmm_alloc_ordered_workqueue
static inline void ms912x_release_workqueue(struct drm_device *dev, void *wq)
{
	destroy_workqueue(wq);
}

#define drmm_alloc_ordered_workqueue(dev, fmt, flags, args...)		\
({									\
	struct workqueue_struct *__wq =					\
		alloc_ordered_workqueue(fmt, flags, ##args);		\
	int __ret = __wq ? drmm_add_action_or_reset(dev,		\
			ms912x_release_workqueue, __wq) : -ENOMEM;	\
	__ret ? ERR_PTR(__ret) : __wq;					\
})
#endif

#endif
