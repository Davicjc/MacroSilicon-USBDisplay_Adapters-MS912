// SPDX-License-Identifier: GPL-2.0-only

#include <linux/array_size.h>
#include <linux/build_bug.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/lockdep.h>
#include <linux/minmax.h>
#include <linux/moduleparam.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#include <drm/drm_atomic_state_helper.h>
#include <drm/drm_connector.h>
#include <drm/drm_edid.h>
#include <drm/drm_encoder.h>
#include <drm/drm_modes.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_print.h>

#include "ms912x.h"

static int ms912x_forced_port = -1;
module_param_named(port_type, ms912x_forced_port, int, 0644);
MODULE_PARM_DESC(port_type,
		 "Video output: 2 = VGA, 5 = HDMI, -1 = the one the chip reports (default). A change applies at once, -1 when the adapter was unplugged for 5 seconds");

/*
 * With a monitor that has no EDID, VGA adapters can report a TV output, and
 * the chip then generates a TV signal. Use VGA instead.
 * HDMI is also what the chip reports after power-up, until it has found a VGA
 * monitor. So once it has, HDMI means nothing until that monitor is gone.
 */
static int ms912x_pick_port(struct ms912x_device *ms912x, int detected)
{
	int forced = READ_ONCE(ms912x_forced_port);

	if (forced >= MS912X_VIDEO_PORT_CVBS &&
	    forced <= MS912X_VIDEO_PORT_DIGITAL)
		return forced;

	switch (detected) {
	case MS912X_VIDEO_PORT_CVBS:
	case MS912X_VIDEO_PORT_SVIDEO:
	case MS912X_VIDEO_PORT_CVBS_SVIDEO:
		return MS912X_VIDEO_PORT_VGA;
	case MS912X_VIDEO_PORT_HDMI:
		if (READ_ONCE(ms912x->port_type) == MS912X_VIDEO_PORT_VGA)
			return MS912X_VIDEO_PORT_VGA;
		return detected;
	default:
		return detected;
	}
}

/* On a mode set the chip enables the output named in its port register */
int ms912x_select_port(struct ms912x_device *ms912x)
{
	int detected, port;

	detected = ms912x_read_byte(ms912x, MS912X_REG_VIDEO_PORT);
	if (detected < 0)
		return detected;

	port = ms912x_pick_port(ms912x, detected);
	if (port == detected)
		return 0;

	drm_info(&ms912x->drm, "changing video port type from %d to %d\n",
		 detected, port);
	return ms912x_write_byte(ms912x, MS912X_REG_VIDEO_PORT, port);
}

static int ms912x_read_edid(void *data, u8 *buf, unsigned int block, size_t len)
{
	struct ms912x_device *ms912x = data;
	unsigned int offset;
	u16 address;

	if (len > EDID_LENGTH ||
	    block > (MS912X_XDATA_ADDR_MAX - MS912X_REG_EDID_BASE) /
		    EDID_LENGTH)
		return -EINVAL;

	offset = block * EDID_LENGTH;
	address = MS912X_REG_EDID_BASE + offset;

	return ms912x_read_bytes(ms912x, address, buf, len);
}

#define MS912X_HPD_POLL_MS	500
#define MS912X_HPD_SETTLE_MS	200
/*
 * A few seconds after it is plugged in, the adapter reconnects by itself and
 * finds its monitor again. Don't bother the desktop with that.
 */
#define MS912X_GONE_MS		3000
#define MS912X_MAX_SETUPS	6	/* then try once in 32 seconds */
#define MS912X_SETUP_HELD_MS	60000
#define MS912X_EDID_RETRIES	3
#define MS912X_EDID_RETRY_MS	50
#define MS912X_EDID_CHECK_MS	10000

/*
 * Tells if there is a monitor, and at which port. An adapter that doesn't
 * answer has no monitor either.
 */
static bool ms912x_find_monitor(struct ms912x_device *ms912x, int *port)
{
	u8 data[2];	/* the two registers are neighbours */
	int ret;

	static_assert(MS912X_REG_DISPLAY_STATUS == MS912X_REG_VIDEO_PORT + 1);

	/* Never between the steps of a mode set sequence */
	mutex_lock(&ms912x->seq_lock);
	ret = ms912x_read_bytes(ms912x, MS912X_REG_VIDEO_PORT, data,
				sizeof(data));
	mutex_unlock(&ms912x->seq_lock);

	*port = MS912X_VIDEO_PORT_UNKNOWN;
	if (ret || data[1] != 1)
		return false;

	*port = data[0];
	return true;
}

static const struct drm_edid *
ms912x_read_monitor_edid(struct ms912x_device *ms912x)
{
	const struct drm_edid *edid;
	int retry;

	for (retry = 0; retry < MS912X_EDID_RETRIES; retry++) {
		if (retry)
			msleep(MS912X_EDID_RETRY_MS);

		mutex_lock(&ms912x->seq_lock);
		edid = drm_edid_read_custom(&ms912x->connector,
					    ms912x_read_edid, ms912x);
		mutex_unlock(&ms912x->seq_lock);
		if (edid)
			return edid;
	}

	return NULL;
}

static bool ms912x_same_edid(const struct drm_edid *a, const struct drm_edid *b)
{
	const struct edid *raw_a = drm_edid_raw(a), *raw_b = drm_edid_raw(b);

	if (!raw_a || !raw_b)
		return raw_a == raw_b;

	return raw_a->extensions == raw_b->extensions &&
	       !memcmp(raw_a, raw_b, (raw_a->extensions + 1) * EDID_LENGTH);
}

/*
 * Looks for the adapter and its monitor, and tells the desktop what changed.
 * Runs every half second while an adapter is plugged in. The EDID is read
 * before a monitor is reported, so that userspace never has to wait for the
 * slow HID bus.
 */
void ms912x_hpd_work(struct work_struct *work)
{
	struct ms912x_device *ms912x =
		container_of(to_delayed_work(work), struct ms912x_device,
			     hpd_work);
	int detected, detected2, port_type = MS912X_VIDEO_PORT_UNKNOWN;
	const struct drm_edid *edid = NULL;
	bool was_connected = ms912x->connected;	/* only changed here */
	bool plugged_in, connected, setup, changed;

	plugged_in = ms912x_get_adapter(ms912x) != NULL;
	if (plugged_in)
		ms912x_put_adapter(ms912x);

	connected = plugged_in && ms912x_find_monitor(ms912x, &detected);
	if (connected)
		port_type = ms912x_pick_port(ms912x, detected);

	/* Ignore a single-sample glitch.  The Windows driver also waits
	 * 200 ms after HPD before reading EDID.
	 */
	if (plugged_in &&
	    (connected != READ_ONCE(ms912x->ready) ||
	     (connected && port_type != ms912x->port_type))) {
		msleep(MS912X_HPD_SETTLE_MS);
		if (ms912x_find_monitor(ms912x, &detected2) != connected ||
		    detected2 != detected)
			goto again;
	}

	if (connected) {
		ms912x->last_seen = jiffies;
		/*
		 * The chip can take seconds to find out which output is in
		 * use, and another output needs a mode set.
		 */
		if (port_type != ms912x->port_type)
			ms912x_set_ready(ms912x, false);
	} else {
		/* When it is back it gets mode and picture again */
		ms912x_set_ready(ms912x, false);
		if (was_connected &&
		    time_before(jiffies, ms912x->last_seen +
					 msecs_to_jiffies(MS912X_GONE_MS)))
			goto again;
	}

	setup = connected && !READ_ONCE(ms912x->ready);
	if (setup) {
		drm_info(&ms912x->drm,
			 "chip reports video port type %d, using %d\n",
			 detected, port_type);
		edid = ms912x_read_monitor_edid(ms912x);
		/* The monitor may have disappeared while we were reading. */
		if (!ms912x_find_monitor(ms912x, &detected2)) {
			drm_edid_free(edid);
			goto again;
		}
		/*
		 * If it was only away for a moment, its EDID is known. The port
		 * type isn't if this may be another adapter.
		 */
		ms912x->edid_kept =
			!edid && was_connected && ms912x->edid &&
			ms912x->port_type != MS912X_VIDEO_PORT_UNKNOWN;
		if (ms912x->edid_kept)
			edid = drm_edid_dup(ms912x->edid);
		ms912x->setups = min(ms912x->setups + 1, MS912X_MAX_SETUPS);
		ms912x->last_setup = jiffies;
	} else {
		/*
		 * There is nothing to set up, or the last setup has held. But a
		 * picture that is still on its way could be stuck, so while a
		 * video keeps the adapter busy, only time can tell.
		 */
		if (!work_busy(&ms912x->request.work) ||
		    time_after(jiffies,
			       ms912x->last_setup +
				       msecs_to_jiffies(MS912X_SETUP_HELD_MS)))
			ms912x->setups = 0;
		/* The desktop has no reason to repeat its last change */
		if (connected && (READ_ONCE(ms912x->missed) ||
				  READ_ONCE(ms912x->cursor_missed)))
			ms912x_restore_display(ms912x, false);
		if (connected && ms912x->edid_kept &&
		    time_after(jiffies,
			       ms912x->last_setup +
				       msecs_to_jiffies(MS912X_EDID_CHECK_MS))) {
			/* Without one now, it is probably another monitor */
			ms912x->edid_kept = false;
			edid = ms912x_read_monitor_edid(ms912x);
		} else if (connected == was_connected) {
			goto again;
		}
	}

	mutex_lock(&ms912x->hpd_lock);
	changed = connected != was_connected ||
		  port_type != ms912x->port_type ||
		  !ms912x_same_edid(edid, ms912x->edid);
	swap(ms912x->edid, edid);
	WRITE_ONCE(ms912x->port_type, port_type);
	ms912x->connected = connected;
	mutex_unlock(&ms912x->hpd_lock);
	drm_edid_free(edid);
	was_connected = connected;

	/* The desktop may not have noticed that the monitor was away */
	if (setup)
		ms912x_restore_display(ms912x, true);
	/* Makes Xorg look at the outputs of all graphics cards */
	if (changed)
		drm_kms_helper_hotplug_event(&ms912x->drm);
again:
	/*
	 * Without an adapter, go on until its monitor is reported as gone. If
	 * a setup doesn't hold, wait twice as long after the next one.
	 */
	if (plugged_in || was_connected)
		queue_delayed_work(system_long_wq, &ms912x->hpd_work,
				   msecs_to_jiffies(MS912X_HPD_POLL_MS <<
						    ms912x->setups));
}

/* Only while the work is stopped */
void ms912x_start(struct ms912x_device *ms912x)
{
	ms912x->last_seen = jiffies;
	ms912x->setups = 0;
	mod_delayed_work(system_long_wq, &ms912x->hpd_work, 0);
}

/* After this, only the caller uses the adapter */
void ms912x_stop(struct ms912x_device *ms912x)
{
	cancel_delayed_work_sync(&ms912x->hpd_work);
	ms912x_set_ready(ms912x, false);
	cancel_work_sync(&ms912x->request.work);
}

static int ms912x_add_cea_modes(struct drm_connector *connector,
				const u8 *vics, size_t num_vics)
{
	struct drm_display_mode *mode;
	unsigned int i;
	int count = 0;

	drm_edid_connector_update(connector, NULL);

	for (i = 0; i < num_vics; i++) {
		mode = drm_display_mode_from_cea_vic(connector->dev, vics[i]);
		if (!mode)
			continue;

		if (!count)
			mode->type |= DRM_MODE_TYPE_PREFERRED;
		drm_mode_probed_add(connector, mode);
		count++;
	}

	return count;
}

static int ms912x_add_cvbs_svideo_modes(struct drm_connector *connector)
{
	static const u8 vics[] = {
		2,  /* 720x480p60 */
		17, /* 720x576p50 */
	};

	return ms912x_add_cea_modes(connector, vics, ARRAY_SIZE(vics));
}

static int ms912x_add_ypbpr_modes(struct drm_connector *connector)
{
	static const u8 vics[] = {
		4,  /* 1280x720p60 */
		16, /* 1920x1080p60 */
		2,  /* 720x480p60 */
		17, /* 720x576p50 */
	};

	return ms912x_add_cea_modes(connector, vics, ARRAY_SIZE(vics));
}

static int
ms912x_add_default_hdmi_vga_modes(struct drm_connector *connector)
{
	struct drm_mode_config *mode_config = &connector->dev->mode_config;
	int count;

	drm_edid_connector_update(connector, NULL);
	count = drm_add_modes_noedid(connector, mode_config->max_width,
				     mode_config->max_height);
	if (count)
		drm_set_preferred_mode(connector, 1024, 768);

	return count;
}

static int ms912x_add_custom_modes(struct drm_connector *connector)
{
	struct ms912x_device *ms912x = to_ms912x(connector->dev);
	struct drm_display_mode *mode;
	unsigned int i;
	int count = 0;

	lockdep_assert_held(&ms912x->hpd_lock);

	for (i = 0; i < ms912x->num_custom_modes; i++) {
		mode = drm_mode_duplicate(
			connector->dev,
			&ms912x->custom_modes[i].display_mode);
		if (!mode)
			continue;

		drm_mode_probed_add(connector, mode);
		count++;
	}

	return count;
}

/* Never touch USB here: this can be called while userspace holds a
 * compositor-wide lock.
 */
static int ms912x_connector_get_modes(struct drm_connector *connector)
{
	struct ms912x_device *ms912x = to_ms912x(connector->dev);
	const struct drm_edid *edid = NULL;
	enum ms912x_video_port port_type;
	int ret;

	mutex_lock(&ms912x->hpd_lock);
	ret = ms912x_add_custom_modes(connector);
	port_type = ms912x->port_type;
	if (ms912x->edid)
		edid = drm_edid_dup(ms912x->edid);
	mutex_unlock(&ms912x->hpd_lock);

	switch (port_type) {
	case MS912X_VIDEO_PORT_CVBS:
	case MS912X_VIDEO_PORT_SVIDEO:
	case MS912X_VIDEO_PORT_CVBS_SVIDEO:
		ret += ms912x_add_cvbs_svideo_modes(connector);
		break;
	case MS912X_VIDEO_PORT_YPBPR:
		ret += ms912x_add_ypbpr_modes(connector);
		break;
	default:
		if (!edid)
			ret += ms912x_add_default_hdmi_vga_modes(connector);
		else if (drm_edid_connector_update(connector, edid) >= 0)
			ret += drm_edid_connector_add_modes(connector);
	}

	drm_edid_free(edid);
	return ret;
}

static enum drm_connector_status ms912x_detect(struct drm_connector *connector,
					       bool force)
{
	struct ms912x_device *ms912x = to_ms912x(connector->dev);
	bool connected;

	mutex_lock(&ms912x->hpd_lock);
	connected = ms912x->connected;
	mutex_unlock(&ms912x->hpd_lock);

	return connected ? connector_status_connected :
			   connector_status_disconnected;
}

static const struct drm_encoder_funcs ms912x_encoder_funcs = {
	.destroy = drm_encoder_cleanup,
};

static const struct drm_connector_helper_funcs ms912x_connector_helper_funcs = {
	.get_modes = ms912x_connector_get_modes,
};

static const struct drm_connector_funcs ms912x_connector_funcs = {
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = drm_connector_cleanup,
	.detect = ms912x_detect,
	.reset = drm_atomic_helper_connector_reset,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

/*
 * The connector is there before any adapter, so its type can't follow the
 * chip's video port type. It only names the output: VGA-1.
 */
int ms912x_connector_init(struct ms912x_device *ms912x)
{
	int ret;

	ret = drm_encoder_init(&ms912x->drm, &ms912x->encoder,
			       &ms912x_encoder_funcs, DRM_MODE_ENCODER_DAC,
			       NULL);
	if (ret)
		return ret;
	ms912x->encoder.possible_crtcs = drm_crtc_mask(&ms912x->crtc);

	drm_connector_helper_add(&ms912x->connector,
				 &ms912x_connector_helper_funcs);
	ret = drm_connector_init(&ms912x->drm, &ms912x->connector,
				 &ms912x_connector_funcs,
				 DRM_MODE_CONNECTOR_VGA);
	if (ret)
		return ret;

	/* HPD is polled by ms912x_hpd_work(), not by DRM core. */
	ms912x->connector.polled = 0;

	return drm_connector_attach_encoder(&ms912x->connector,
					    &ms912x->encoder);
}
