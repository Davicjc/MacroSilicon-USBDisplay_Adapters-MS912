// SPDX-License-Identifier: GPL-2.0-only

#include <linux/dma-mapping.h>
#include <linux/err.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/rwsem.h>
#include <linux/string.h>
#include <linux/usb.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_blend.h>
#include <drm/drm_crtc_helper.h>
#include <drm/drm_damage_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_edid.h>
#include <drm/drm_file.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_managed.h>
#include <drm/drm_modeset_lock.h>
#include <drm/drm_print.h>

#include "ms912x.h"

/*
 * The card exists for as long as the module is loaded, and plugging in the
 * adapter only connects a monitor to it. A card that came and went with the
 * adapter would be trouble: Xorg can crash when a card vanishes, and KDE
 * Plasma 5 can't switch on the outputs of one that appears after login.
 */
static struct platform_device *ms912x_pdev;
static struct ms912x_device *ms912x_card;

/*
 * Xorg waits for vblank events, which this driver doesn't send, unless the
 * device's path contains "usb" (see msEnableSharedPixmapFlipping()).
 */
#define MS912X_CARD_NAME	"ms912x-usb"

/*
 * Returns the adapter, which then stays until ms912x_put_adapter(), or NULL
 * if there is none. Don't nest these calls.
 */
struct usb_device *ms912x_get_adapter(struct ms912x_device *ms912x)
{
	down_read(&ms912x->intf_lock);
	if (ms912x->intf)
		return interface_to_usbdev(ms912x->intf);

	up_read(&ms912x->intf_lock);
	return NULL;
}

void ms912x_put_adapter(struct ms912x_device *ms912x)
{
	up_read(&ms912x->intf_lock);
}

DEFINE_DRM_GEM_FOPS(ms912x_driver_fops);

static const struct drm_driver ms912x_drm_driver = {
	.driver_features = DRIVER_ATOMIC | DRIVER_GEM | DRIVER_MODESET,

	/* GEM hooks */
	.fops = &ms912x_driver_fops,
	DRM_GEM_SHMEM_DRIVER_OPS,
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 14, 0)
	.date = "20261103",
#endif

	.name = DRIVER_NAME,
	.desc = DRIVER_DESC,
	.major = DRIVER_MAJOR,
	.minor = DRIVER_MINOR,
};

static const struct drm_mode_config_funcs ms912x_mode_config_funcs = {
	.fb_create = drm_gem_fb_create_with_dirty,
	.atomic_check = drm_atomic_helper_check,
	.atomic_commit = drm_atomic_helper_commit,
};

static const struct drm_mode_config_helper_funcs
ms912x_mode_config_helper_funcs = {
	.atomic_commit_tail = drm_atomic_helper_commit_tail_rpm,
};

static const struct ms912x_mode ms912x_mode_list[] = {
	/* Found in captures of the Windows driver and dumped from device */
	MS912X_MODE(720, 480, 60, 0x02), /* 60.00 Hz */
	MS912X_MODE(720, 576, 50, 0x11), /* 50.00 Hz */
	MS912X_MODE(1280,  720, 50, 0x13), /* 50.00 Hz */
	MS912X_MODE(1920, 1080, 50, 0x1f), /* 50.00 Hz */
	MS912X_MODE(1920, 1080, 30, 0x22), /* 30.00 Hz */
	MS912X_MODE(640, 480, 60, 0x40), /* 59.94 Hz */
	MS912X_MODE(800, 600, 60, 0x42), /* 60.32 Hz */
	MS912X_MODE(800, 600, 75, 0x44), /* 75.00 Hz */
	MS912X_MODE(1024,  768, 60, 0x47), /* 60.00 Hz */
	MS912X_MODE(1024,  768, 75, 0x49), /* 75.03 Hz */
	MS912X_MODE(1152,  864, 60, 0x4c), /* 60.00 Hz */
	MS912X_MODE(1280,  600, 60, 0x4e), /* 60.00 Hz */
	MS912X_MODE(1280,  720, 60, 0x4f), /* 60.00 Hz */
	MS912X_MODE(1280,  768, 60, 0x54), /* 59.87 Hz */
	MS912X_MODE(1280,  768, 75, 0x56), /* 74.89 Hz */
	MS912X_MODE(1280,  800, 60, 0x57), /* 59.81 Hz */
	MS912X_MODE(1280,  960, 60, 0x5b), /* 60.00 Hz */
	MS912X_MODE(1280, 1024, 60, 0x60), /* 60.02 Hz */
	MS912X_MODE(1280, 1024, 75, 0x61), /* 75.02 Hz */
	MS912X_MODE(1360,  768, 60, 0x64), /* 60.02 Hz */
	MS912X_MODE(1366,  768, 60, 0x66), /* 59.79 Hz */
	MS912X_MODE(1400, 1050, 60, 0x67), /* 59.98 Hz */
	MS912X_MODE(1440,  900, 60, 0x6b), /* 59.89 Hz */
	MS912X_MODE(1600, 1200, 60, 0x73), /* 60.00 Hz */
	MS912X_MODE(1680, 1050, 60, 0x78), /* 59.95 Hz */
	MS912X_MODE(1920, 1080, 60, 0x81), /* 60.00 Hz */
};

static bool ms912x_mode_matches(const struct ms912x_mode *ms_mode,
				const struct drm_display_mode *mode)
{
	return ms_mode->width == mode->hdisplay &&
	       ms_mode->height == mode->vdisplay &&
	       ms_mode->hz == drm_mode_vrefresh(mode);
}

static bool ms912x_get_mode(struct ms912x_device *ms912x,
			    const struct drm_display_mode *mode,
			    struct ms912x_mode *found)
{
	unsigned int i;

	mutex_lock(&ms912x->hpd_lock);
	for (i = 0; i < ms912x->num_custom_modes; i++) {
		if (ms912x_mode_matches(&ms912x->custom_modes[i].mode, mode)) {
			*found = ms912x->custom_modes[i].mode;
			mutex_unlock(&ms912x->hpd_lock);
			return true;
		}
	}
	mutex_unlock(&ms912x->hpd_lock);

	for (i = 0; i < ARRAY_SIZE(ms912x_mode_list); i++) {
		if (ms912x_mode_matches(&ms912x_mode_list[i], mode)) {
			*found = ms912x_mode_list[i];
			return true;
		}
	}
	return false;
}

/* The callers of these two hold seq_lock */
static void ms912x_switch_on(struct ms912x_device *ms912x,
			     const struct ms912x_mode *mode)
{
	int ret;

	ret = ms912x_select_port(ms912x);
	if (!ret)
		ret = ms912x_power_on(ms912x);
	if (!ret)
		ret = ms912x_set_resolution(ms912x, mode);
	if (!ret)
		return;

	WRITE_ONCE(ms912x->ready, false);
	if (ret != -ENODEV)
		drm_err(&ms912x->drm, "failed to set display mode: %d\n", ret);
}

static void ms912x_switch_off(struct ms912x_device *ms912x)
{
	int ret = ms912x_power_off(ms912x);

	if (ret && ret != -ENODEV)
		drm_err(&ms912x->drm, "failed to power off display: %d\n", ret);
	/* If it refuses, still try to switch on when that comes next */
	if (ret == -ETIMEDOUT)
		WRITE_ONCE(ms912x->ready, false);
}

/*
 * Takes seq_lock for a change by the desktop. Returns false, and doesn't wait
 * for an adapter that may not answer, if the change can't be sent now. It isn't
 * lost: hpd_work sends the desktop's latest state once it has set ready.
 */
static bool ms912x_lock_if_ready(struct ms912x_device *ms912x)
{
	if (!READ_ONCE(ms912x->ready))
		return false;

	mutex_lock(&ms912x->seq_lock);
	if (ms912x->ready)
		return true;

	mutex_unlock(&ms912x->seq_lock);
	return false;
}

static void ms912x_crtc_atomic_enable(struct drm_crtc *crtc,
				      struct ms912x_atomic_state *state)
{
	struct drm_crtc_state *crtc_state =
		drm_atomic_get_new_crtc_state(state, crtc);
	struct ms912x_device *ms912x = to_ms912x(crtc->dev);
	struct ms912x_mode ms_mode;

	if (!ms912x_get_mode(ms912x, &crtc_state->mode, &ms_mode)) {
		drm_err(crtc->dev, "unsupported mode passed to CRTC enable\n");
		return;
	}

	if (ms912x_lock_if_ready(ms912x)) {
		ms912x_switch_on(ms912x, &ms_mode);
		mutex_unlock(&ms912x->seq_lock);
	}
}

static void ms912x_crtc_atomic_disable(struct drm_crtc *crtc,
				       struct ms912x_atomic_state *state)
{
	struct ms912x_device *ms912x = to_ms912x(crtc->dev);

	cancel_work_sync(&ms912x->request.work);
	/* Switching on copies the whole screen anyway */
	WRITE_ONCE(ms912x->missed, false);
	WRITE_ONCE(ms912x->cursor_missed, false);
	if (ms912x_lock_if_ready(ms912x)) {
		ms912x_switch_off(ms912x);
		mutex_unlock(&ms912x->seq_lock);
	}
}

/* Sends picture and mouse pointer together, now that both are up to date */
static void ms912x_crtc_atomic_flush(struct drm_crtc *crtc,
				     struct ms912x_atomic_state *state)
{
	struct ms912x_device *ms912x = to_ms912x(crtc->dev);

	queue_work(ms912x->workqueue, &ms912x->request.work);
}

void ms912x_set_ready(struct ms912x_device *ms912x, bool ready)
{
	mutex_lock(&ms912x->seq_lock);
	WRITE_ONCE(ms912x->ready, ready);
	mutex_unlock(&ms912x->seq_lock);
}

/*
 * Brings an adapter that is new, was away, or lost its settings during sleep
 * to the state that the desktop left the display in: mode and picture, or off.
 * Without a mode set it only sends what is missing in the picture.
 */
void ms912x_restore_display(struct ms912x_device *ms912x, bool mode_set)
{
	struct drm_device *dev = &ms912x->drm;
	struct drm_modeset_acquire_ctx ctx;
	struct ms912x_atomic_state *state;
	struct drm_crtc_state *crtc_state;
	int ret;

	DRM_MODESET_LOCK_ALL_BEGIN(dev, ctx, 0, ret);
	if (mode_set)
		ms912x_set_ready(ms912x, true);
	state = drm_atomic_helper_duplicate_state(dev, &ctx);
	if (IS_ERR(state)) {
		ret = PTR_ERR(state);
	} else {
		crtc_state = drm_atomic_get_new_crtc_state(state, &ms912x->crtc);
		if (crtc_state && crtc_state->active) {
			crtc_state->mode_changed = mode_set;
			ret = drm_atomic_helper_commit_duplicated_state(state,
									&ctx);
		} else if (mode_set) {
			mutex_lock(&ms912x->seq_lock);
			ms912x_switch_off(ms912x);
			mutex_unlock(&ms912x->seq_lock);
		}
		ms912x_atomic_state_put(state);
	}
	DRM_MODESET_LOCK_ALL_END(dev, ctx, ret);
	if (ret) {
		if (mode_set)
			ms912x_set_ready(ms912x, false);
		drm_err_ratelimited(dev, "failed to restore the display: %d\n",
				    ret);
	}
}

static enum drm_mode_status
ms912x_crtc_mode_valid(struct drm_crtc *crtc,
		       const struct drm_display_mode *mode)
{
	struct ms912x_device *ms912x = to_ms912x(crtc->dev);
	struct ms912x_mode ms_mode;

	return ms912x_get_mode(ms912x, mode, &ms_mode) ? MODE_OK : MODE_BAD;
}

static int ms912x_plane_atomic_check(struct drm_plane *plane,
				     struct ms912x_atomic_state *state)
{
	struct drm_plane_state *old_plane_state;
	struct drm_plane_state *new_plane_state;
	struct drm_crtc_state *crtc_state = NULL;

	old_plane_state = drm_atomic_get_old_plane_state(state, plane);
	new_plane_state = drm_atomic_get_new_plane_state(state, plane);
	if (new_plane_state->crtc)
		crtc_state = drm_atomic_get_new_crtc_state(state,
							   new_plane_state->crtc);

	/*
	 * A mode set does change how the device interprets the framebuffer
	 * so ask for a full plane update for the first frame after one.
	 */
	new_plane_state->ignore_damage_clips =
		old_plane_state->fb != new_plane_state->fb ||
		(crtc_state && drm_atomic_crtc_needs_modeset(crtc_state));

	return drm_atomic_helper_check_plane_state(new_plane_state, crtc_state,
						   DRM_PLANE_NO_SCALING,
						   DRM_PLANE_NO_SCALING,
						   false, false);
}

static void ms912x_plane_atomic_update(struct drm_plane *plane,
				       struct ms912x_atomic_state *state)
{
	struct drm_plane_state *old_plane_state;
	struct drm_plane_state *new_plane_state;
	struct drm_crtc_state *new_crtc_state;
	struct drm_shadow_plane_state *shadow_plane_state;
	struct ms912x_device *ms912x = to_ms912x(plane->dev);
	struct iosys_map map;
	struct drm_rect rect;
	int x, y;

	old_plane_state = drm_atomic_get_old_plane_state(state, plane);
	new_plane_state = drm_atomic_get_new_plane_state(state, plane);

	if (!new_plane_state->fb)
		return;
	new_crtc_state = drm_atomic_get_new_crtc_state(state,
						       new_plane_state->crtc);
	shadow_plane_state = to_drm_shadow_plane_state(new_plane_state);

	/*
	 * Damage from the previous mode may not fit the new one. The cursor
	 * plane, if it is in use, is updated right after this one.
	 */
	if (drm_atomic_crtc_needs_modeset(new_crtc_state)) {
		mutex_lock(&ms912x->shadow_lock);
		ms912x_clear_rect(&ms912x->dirty_rect);
		ms912x_clear_rect(&ms912x->sent_rect);
		ms912x_clear_rect(&ms912x->cursor_rect);
		ms912x->shadow_valid = false;
		ms912x->width = new_crtc_state->mode.hdisplay;
		ms912x->height = new_crtc_state->mode.vdisplay;
		mutex_unlock(&ms912x->shadow_lock);
	}

	if (!drm_atomic_helper_damage_merged(old_plane_state, new_plane_state,
					     &rect))
		return;

	/* The screen can show any part of a larger framebuffer */
	x = new_plane_state->src.x1 >> 16;
	y = new_plane_state->src.y1 >> 16;
	map = IOSYS_MAP_INIT_OFFSET(&shadow_plane_state->data[0],
				    y * new_plane_state->fb->pitches[0] +
				    x * 4);
	drm_rect_translate(&rect, -x, -y);
	/* and the framebuffer can begin outside of the screen */
	if (!drm_rect_intersect(&rect, &new_plane_state->dst))
		return;
	ms912x_fb_send_rect(new_plane_state->fb, &map,
			    &shadow_plane_state->fmtcnv_state, &rect);
}

static int ms912x_cursor_atomic_check(struct drm_plane *plane,
				      struct ms912x_atomic_state *state)
{
	struct drm_plane_state *plane_state =
		drm_atomic_get_new_plane_state(state, plane);
	struct drm_crtc_state *crtc_state = NULL;

	if (plane_state->crtc)
		crtc_state = drm_atomic_get_new_crtc_state(state,
							   plane_state->crtc);
	if (plane_state->crtc_w > MS912X_CURSOR_SIZE ||
	    plane_state->crtc_h > MS912X_CURSOR_SIZE)
		return -EINVAL;

	return drm_atomic_helper_check_plane_state(plane_state, crtc_state,
						   DRM_PLANE_NO_SCALING,
						   DRM_PLANE_NO_SCALING,
						   true, true);
}

/* Is also called when the plane is switched off */
static void ms912x_cursor_atomic_update(struct drm_plane *plane,
					struct ms912x_atomic_state *state)
{
	struct drm_plane_state *plane_state =
		drm_atomic_get_new_plane_state(state, plane);

	ms912x_set_cursor(to_ms912x(plane->dev), plane_state,
			  &to_drm_shadow_plane_state(plane_state)->data[0]);
}

static const struct drm_crtc_helper_funcs ms912x_crtc_helper_funcs = {
	.mode_valid = ms912x_crtc_mode_valid,
	.atomic_check = drm_crtc_helper_atomic_check,
	.atomic_enable = ms912x_crtc_atomic_enable,
	.atomic_disable = ms912x_crtc_atomic_disable,
	.atomic_flush = ms912x_crtc_atomic_flush,
};

static const struct drm_crtc_funcs ms912x_crtc_funcs = {
	.reset = drm_atomic_helper_crtc_reset,
	.destroy = drm_crtc_cleanup,
	.set_config = drm_atomic_helper_set_config,
	.page_flip = drm_atomic_helper_page_flip,
	.atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_crtc_destroy_state,
};

static const struct drm_plane_helper_funcs ms912x_plane_helper_funcs = {
	DRM_GEM_SHADOW_PLANE_HELPER_FUNCS,
	.atomic_check = ms912x_plane_atomic_check,
	.atomic_update = ms912x_plane_atomic_update,
};

/*
 * The adapter can't show a mouse pointer, so the driver adds it to the picture.
 * Without this plane, Xorg would draw the pointer in software on the screens
 * of all graphics cards, and there it flickers.
 */
static const struct drm_plane_helper_funcs ms912x_cursor_helper_funcs = {
	DRM_GEM_SHADOW_PLANE_HELPER_FUNCS,
	.atomic_check = ms912x_cursor_atomic_check,
	.atomic_update = ms912x_cursor_atomic_update,
};

static const struct drm_plane_funcs ms912x_plane_funcs = {
	.update_plane = drm_atomic_helper_update_plane,
	.disable_plane = drm_atomic_helper_disable_plane,
	.destroy = drm_plane_cleanup,
	DRM_GEM_SHADOW_PLANE_FUNCS,
};

static const u32 ms912x_plane_formats[] = {
	DRM_FORMAT_XRGB8888,
};

static const u32 ms912x_cursor_formats[] = {
	DRM_FORMAT_ARGB8888,
};

static void ms912x_free_buffers(struct drm_device *dev, void *unused)
{
	struct ms912x_device *ms912x = to_ms912x(dev);

	ms912x_free_request(&ms912x->request);
	vfree(ms912x->shadow);
	drm_edid_free(ms912x->edid);
}

static int ms912x_init_card(struct ms912x_device *ms912x)
{
	struct drm_device *dev = &ms912x->drm;
	int ret;

	init_rwsem(&ms912x->intf_lock);
	mutex_init(&ms912x->ctrl_lock);
	mutex_init(&ms912x->seq_lock);
	mutex_init(&ms912x->hpd_lock);
	mutex_init(&ms912x->shadow_lock);
	INIT_DELAYED_WORK(&ms912x->hpd_work, ms912x_hpd_work);
	ms912x->port_type = MS912X_VIDEO_PORT_UNKNOWN;
	ms912x_clear_rect(&ms912x->dirty_rect);
	ms912x_clear_rect(&ms912x->sent_rect);
	ms912x_clear_rect(&ms912x->cursor_rect);

	/* Other GPUs map the buffers that they share with this device */
	ret = dma_coerce_mask_and_coherent(dev->dev, DMA_BIT_MASK(64));
	if (ret)
		return ret;

	ret = drmm_add_action_or_reset(dev, ms912x_free_buffers, NULL);
	if (ret)
		return ret;

	ms912x->shadow = vzalloc(MS912X_SHADOW_SIZE);
	if (!ms912x->shadow)
		return -ENOMEM;

	ms912x->cursor = drmm_kcalloc(dev, MS912X_CURSOR_SIZE *
				      MS912X_CURSOR_SIZE,
				      sizeof(*ms912x->cursor), GFP_KERNEL);
	if (!ms912x->cursor)
		return -ENOMEM;

	ret = ms912x_init_request(ms912x, &ms912x->request,
				  MS912X_MAX_TRANSFER_LEN);
	if (ret)
		return ret;

	ms912x->workqueue =
		drmm_alloc_ordered_workqueue(dev, DRIVER_NAME, 0);
	if (IS_ERR(ms912x->workqueue))
		return PTR_ERR(ms912x->workqueue);

	ret = drmm_mode_config_init(dev);
	if (ret)
		return ret;

	dev->mode_config.min_width = 0;
	dev->mode_config.max_width = MS912X_MAX_WIDTH;
	dev->mode_config.min_height = 0;
	dev->mode_config.max_height = MS912X_MAX_HEIGHT;
	dev->mode_config.cursor_width = MS912X_CURSOR_SIZE;
	dev->mode_config.cursor_height = MS912X_CURSOR_SIZE;
	dev->mode_config.funcs = &ms912x_mode_config_funcs;
	dev->mode_config.helper_private = &ms912x_mode_config_helper_funcs;

	ret = drm_universal_plane_init(dev, &ms912x->plane, 0,
				       &ms912x_plane_funcs,
				       ms912x_plane_formats,
				       ARRAY_SIZE(ms912x_plane_formats), NULL,
				       DRM_PLANE_TYPE_PRIMARY, NULL);
	if (ret)
		return ret;
	drm_plane_helper_add(&ms912x->plane, &ms912x_plane_helper_funcs);
	drm_plane_enable_fb_damage_clips(&ms912x->plane);

	ret = drm_universal_plane_init(dev, &ms912x->cursor_plane, 0,
				       &ms912x_plane_funcs,
				       ms912x_cursor_formats,
				       ARRAY_SIZE(ms912x_cursor_formats), NULL,
				       DRM_PLANE_TYPE_CURSOR, NULL);
	if (ret)
		return ret;
	drm_plane_helper_add(&ms912x->cursor_plane, &ms912x_cursor_helper_funcs);
	ret = drm_plane_create_blend_mode_property(
		&ms912x->cursor_plane, BIT(DRM_MODE_BLEND_PREMULTI));
	if (ret)
		return ret;

	ret = drm_crtc_init_with_planes(dev, &ms912x->crtc, &ms912x->plane,
					&ms912x->cursor_plane,
					&ms912x_crtc_funcs, NULL);
	if (ret)
		return ret;
	drm_crtc_helper_add(&ms912x->crtc, &ms912x_crtc_helper_funcs);

	ret = ms912x_connector_init(ms912x);
	if (ret)
		return ret;

	drm_mode_config_reset(dev);
	return drm_dev_register(dev, 0);
}

static int ms912x_create_card(void)
{
	int ret;

	ms912x_pdev = platform_device_register_simple(MS912X_CARD_NAME,
						      PLATFORM_DEVID_NONE,
						      NULL, 0);
	if (IS_ERR(ms912x_pdev))
		return PTR_ERR(ms912x_pdev);

	if (!devres_open_group(&ms912x_pdev->dev, NULL, GFP_KERNEL)) {
		ret = -ENOMEM;
		goto err_unregister;
	}

	ms912x_card = devm_drm_dev_alloc(&ms912x_pdev->dev, &ms912x_drm_driver,
					 struct ms912x_device, drm);
	if (IS_ERR(ms912x_card))
		ret = PTR_ERR(ms912x_card);
	else
		ret = ms912x_init_card(ms912x_card);
	if (!ret)
		return 0;

	devres_release_group(&ms912x_pdev->dev, NULL);
err_unregister:
	platform_device_unregister(ms912x_pdev);
	return ret;
}

static void ms912x_destroy_card(void)
{
	ms912x_stop(ms912x_card);
	drm_dev_unregister(&ms912x_card->drm);
	drm_atomic_helper_shutdown(&ms912x_card->drm);
	cancel_work_sync(&ms912x_card->request.work);
	devres_release_group(&ms912x_pdev->dev, NULL);
	platform_device_unregister(ms912x_pdev);
}

static const u8 ms912x_bulk_out_endpoints[] = {
	MS912X_BULK_OUT_ENDPOINT, 0
};

/* Held while an adapter comes, goes, falls asleep or wakes up */
static DEFINE_MUTEX(ms912x_attach_lock);

static void ms912x_set_adapter(struct ms912x_device *ms912x,
			       struct usb_interface *interface)
{
	ms912x_stop(ms912x);
	down_write(&ms912x->intf_lock);
	ms912x->intf = interface;
	if (interface)
		ms912x->bulk_pipe =
			usb_sndbulkpipe(interface_to_usbdev(interface),
					MS912X_BULK_OUT_ENDPOINT);
	up_write(&ms912x->intf_lock);
}

static void ms912x_init_adapter(struct ms912x_device *ms912x)
{
	const struct usb_device_descriptor *usb =
		&interface_to_usbdev(ms912x->intf)->descriptor;
	struct ms912x_custom_mode modes[MS912X_MAX_CUSTOM_MODES];
	unsigned int i, num_modes;
	bool same;
	int ret;

	ret = ms912x_read_custom_timing(ms912x, modes, &num_modes);
	if (ret)
		drm_warn(&ms912x->drm,
			 "failed to read custom timing: %d\n", ret);
	for (i = 0; i < num_modes; i++)
		drm_info(&ms912x->drm, "custom mode %dx%d@%d uses mode 0x%02x\n",
			 modes[i].mode.width, modes[i].mode.height,
			 modes[i].mode.hz, modes[i].mode.mode);

	mutex_lock(&ms912x->hpd_lock);
	/*
	 * After a longer time, at another USB port, with another USB ID or with
	 * other custom modes it may be another adapter. Then forget the last
	 * one, which also makes hpd_work tell the desktop.
	 */
	same = ms912x->connected && !memcmp(&ms912x->usb, usb, sizeof(*usb)) &&
	       !strcmp(ms912x->usb_name, dev_name(&ms912x->intf->dev));
	if (!ret)
		same = same && num_modes == ms912x->num_custom_modes &&
		       !memcmp(ms912x->custom_modes, modes,
			       num_modes * sizeof(*modes));
	if (!same) {
		memcpy(ms912x->custom_modes, modes, num_modes * sizeof(*modes));
		ms912x->num_custom_modes = num_modes;
		strscpy(ms912x->usb_name, dev_name(&ms912x->intf->dev),
			sizeof(ms912x->usb_name));
		ms912x->usb = *usb;
		WRITE_ONCE(ms912x->port_type, MS912X_VIDEO_PORT_UNKNOWN);
	}
	mutex_unlock(&ms912x->hpd_lock);

	/* This stops weird behavior in the device */
	mutex_lock(&ms912x->seq_lock);
	ret = ms912x_set_resolution(ms912x, &ms912x_mode_list[0]);
	mutex_unlock(&ms912x->seq_lock);
	if (ret)
		drm_warn(&ms912x->drm, "failed to set the first mode: %d\n",
			 ret);
}

/* Afterwards nothing happens until ms912x_start() */
static void ms912x_switch_off_and_stop(struct ms912x_device *ms912x)
{
	ms912x_stop(ms912x);
	mutex_lock(&ms912x->seq_lock);
	ms912x_switch_off(ms912x);
	mutex_unlock(&ms912x->seq_lock);
}

static int ms912x_usb_probe(struct usb_interface *interface,
			    const struct usb_device_id *id)
{
	struct ms912x_device *ms912x = ms912x_card;

	if (!usb_check_bulk_endpoints(interface, ms912x_bulk_out_endpoints))
		return -ENXIO;

	mutex_lock(&ms912x_attach_lock);
	/*
	 * An adapter that moves to another port may arrive there before it is
	 * reported as gone from the old one. So the latest adapter is used, and
	 * the callbacks below ignore all others.
	 */
	if (ms912x->intf) {
		dev_info(&interface->dev, "replaces the adapter at %s\n",
			 dev_name(&ms912x->intf->dev));
		ms912x_switch_off_and_stop(ms912x);
	}
	usb_set_intfdata(interface, ms912x);
	ms912x_set_adapter(ms912x, interface);
	ms912x_init_adapter(ms912x);
	ms912x_start(ms912x);
	mutex_unlock(&ms912x_attach_lock);
	return 0;
}

static void ms912x_usb_disconnect(struct usb_interface *interface)
{
	struct ms912x_device *ms912x = usb_get_intfdata(interface);

	mutex_lock(&ms912x_attach_lock);
	if (ms912x->intf == interface) {
		/* The adapter is still there if only the driver goes */
		ms912x_switch_off_and_stop(ms912x);
		ms912x_set_adapter(ms912x, NULL);
		ms912x_start(ms912x);
	}
	mutex_unlock(&ms912x_attach_lock);
}

/* Also runs at shutdown */
static void ms912x_usb_stop(struct usb_interface *interface)
{
	struct ms912x_device *ms912x = usb_get_intfdata(interface);

	mutex_lock(&ms912x_attach_lock);
	if (ms912x->intf == interface)
		ms912x_switch_off_and_stop(ms912x);
	mutex_unlock(&ms912x_attach_lock);
}

static int ms912x_usb_suspend(struct usb_interface *interface,
			      pm_message_t message)
{
	ms912x_usb_stop(interface);
	return 0;
}

static int ms912x_usb_resume(struct usb_interface *interface)
{
	struct ms912x_device *ms912x = usb_get_intfdata(interface);

	mutex_lock(&ms912x_attach_lock);
	/* Finds the monitor again and restores the display */
	if (ms912x->intf == interface)
		ms912x_start(ms912x);
	mutex_unlock(&ms912x_attach_lock);
	return 0;
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 11, 0)
/* struct usb_driver has no shutdown callback on these kernels */
static void ms912x_dev_shutdown(struct device *dev)
{
	ms912x_usb_stop(to_usb_interface(dev));
}
#endif

/*
 * No MODULE_DEVICE_TABLE(): the module has to be loaded at boot, before Xorg
 * starts, and not when the adapter is plugged in.
 */
static const struct usb_device_id id_table[] = {
	/* USB 2 */
	{ USB_DEVICE_AND_INTERFACE_INFO(0x534d, 0x6021, 0xff, 0x00, 0x00) },
	/* USB 2 Sometimes this PID will pop up */
	{ USB_DEVICE_AND_INTERFACE_INFO(0x534d, 0x0821, 0xff, 0x00, 0x00) },
	/* USB 3 */
	{ USB_DEVICE_AND_INTERFACE_INFO(0x345f, 0x9132, 0xff, 0x00, 0x00) },
	{ USB_DEVICE_AND_INTERFACE_INFO(0x345f, 0x9133, 0xff, 0x00, 0x00) },
	{ USB_DEVICE_AND_INTERFACE_INFO(0x345f, 0x9135, 0xff, 0x00, 0x00) },
	{ }
};

static struct usb_driver ms912x_driver = {
	.name = DRIVER_NAME,
	.probe = ms912x_usb_probe,
	.disconnect = ms912x_usb_disconnect,
	.suspend = ms912x_usb_suspend,
	.resume = ms912x_usb_resume,
	.reset_resume = ms912x_usb_resume,
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 11, 0)
	.shutdown = ms912x_usb_stop,
#endif
	.id_table = id_table,
	/* Probe waits for the slow HID bus */
	.driver = {
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 11, 0)
		.shutdown = ms912x_dev_shutdown,
#endif
	},
};

static int __init ms912x_init(void)
{
	int ret;

	/* "nomodeset": Xorg must find nothing but the firmware's display */
	if (drm_firmware_drivers_only())
		return -ENODEV;

	ret = ms912x_create_card();
	if (ret)
		return ret;

	ret = usb_register(&ms912x_driver);
	if (ret)
		ms912x_destroy_card();
	return ret;
}
module_init(ms912x_init);

static void __exit ms912x_exit(void)
{
	usb_deregister(&ms912x_driver);
	ms912x_destroy_card();
}
module_exit(ms912x_exit);

MODULE_DESCRIPTION(DRIVER_DESC);
MODULE_LICENSE("GPL");
