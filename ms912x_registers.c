// SPDX-License-Identifier: GPL-2.0-only

#include <asm/byteorder.h>
#include <linux/build_bug.h>
#include <linux/delay.h>
#include <linux/hid.h>
#include <linux/minmax.h>
#include <linux/mutex.h>
#include <linux/string.h>
#include <linux/usb.h>

#include <drm/drm_modes.h>

#include "ms912x.h"

#define MS912X_CTRL_TIMEOUT_MS	1000
#define MS912X_CTRL_TRIES	3
#define MS912X_CTRL_RETRY_MS	10

#define MS912X_REPORT_SIZE	8
static_assert(sizeof(struct ms912x_request) == MS912X_REPORT_SIZE);
static_assert(sizeof(struct ms912x_write_request) == MS912X_REPORT_SIZE);
static_assert(sizeof(struct ms912x_flash_read_request) == MS912X_REPORT_SIZE);

/*
 * Sends a report to the adapter and, for a read request, gets the answer in
 * its place. All requests can be repeated, so a transfer error is no failure
 * yet. An adapter that doesn't answer at all would only hold up the desktop.
 */
static int ms912x_control(struct ms912x_device *ms912x, void *report,
			  bool read)
{
	struct usb_device *usb_dev;
	int ret, tries = MS912X_CTRL_TRIES;

	usb_dev = ms912x_get_adapter(ms912x);
	if (!usb_dev)
		return -ENODEV;

	mutex_lock(&ms912x->ctrl_lock);
	for (;;) {
		ret = usb_control_msg_send(usb_dev, 0, HID_REQ_SET_REPORT,
					   USB_DIR_OUT | USB_TYPE_CLASS |
						   USB_RECIP_INTERFACE,
					   0x0300, 0, report,
					   MS912X_REPORT_SIZE,
					   MS912X_CTRL_TIMEOUT_MS, GFP_KERNEL);
		if (!ret && read)
			ret = usb_control_msg_recv(usb_dev, 0,
						   HID_REQ_GET_REPORT,
						   USB_DIR_IN | USB_TYPE_CLASS |
							   USB_RECIP_INTERFACE,
						   0x0300, 0, report,
						   MS912X_REPORT_SIZE,
						   MS912X_CTRL_TIMEOUT_MS,
						   GFP_KERNEL);
		if (!ret || ret == -ENODEV || ret == -ETIMEDOUT || !--tries)
			break;
		msleep(MS912X_CTRL_RETRY_MS);
	}
	mutex_unlock(&ms912x->ctrl_lock);

	ms912x_put_adapter(ms912x);
	return ret;
}

/*
 * The XDATA read request returns up to four bytes in one response.
 * Read in four-byte chunks instead of issuing one request per byte.
 */
int ms912x_read_bytes(struct ms912x_device *ms912x, u16 address, void *buf,
		      size_t len)
{
	u8 *dst = buf;
	int ret;

	if (len > MS912X_XDATA_SIZE - address)
		return -ERANGE;

	while (len) {
		size_t chunk = min_t(size_t, len, 4);
		struct ms912x_request request = {
			.type = MS912X_REQ_TYPE_READ_BYTE,
			.addr = cpu_to_be16(address),
		};

		ret = ms912x_control(ms912x, &request, true);
		if (ret)
			return ret;

		memcpy(dst, request.data, chunk);
		address += chunk;
		dst += chunk;
		len -= chunk;
	}

	return 0;
}

int ms912x_read_byte(struct ms912x_device *ms912x, u16 address)
{
	u8 data;
	int ret;

	ret = ms912x_read_bytes(ms912x, address, &data, 1);
	if (ret)
		return ret;

	return data;
}

int ms912x_write_byte(struct ms912x_device *ms912x, u16 address, u8 value)
{
	struct ms912x_request request = {
		.type = MS912X_REQ_TYPE_WRITE_BYTE,
		.addr = cpu_to_be16(address),
		.data = { value },
	};

	return ms912x_control(ms912x, &request, false);
}

static int ms912x_read_flash(struct ms912x_device *ms912x, u32 address,
			     void *data, size_t len)
{
	u8 *dst = data;
	int ret;

	if (address > 0xffffff || len > 0x1000000 - address)
		return -ERANGE;

	while (len) {
		size_t chunk = min_t(size_t, len, MS912X_REPORT_SIZE);
		struct ms912x_flash_read_request request = {
			.type = MS912X_REQ_TYPE_READ_FLASH,
			.addr = { address >> 16, address >> 8, address },
		};

		ret = ms912x_control(ms912x, &request, true);
		if (ret)
			return ret;

		memcpy(dst, &request, chunk);
		address += chunk;
		dst += chunk;
		len -= chunk;
	}

	return 0;
}

static int ms912x_custom_timing_base(struct ms912x_device *ms912x)
{
	u8 signature[3];
	int ret;

	/* Read chip signature */
	ret = ms912x_read_byte(ms912x, MS913X_REG_CHIP_ID);
	if (ret < 0)
		return ret;
	signature[0] = ret;

	ret = ms912x_read_byte(ms912x, MS913X_REG_CHIP_ID + 1);
	if (ret < 0)
		return ret;
	signature[1] = ret;

	ret = ms912x_read_byte(ms912x, MS913X_REG_CHIP_ID + 2);
	if (ret < 0)
		return ret;
	signature[2] = ret;

	if (signature[1] == MS913X_CHIP_ID_SIGNATURE_MSB &&
	    signature[2] == MS91XX_CHIP_ID_SIGNATURE_LSB)
		return MS913X_CUSTOM_TIMING_BASE;

	ret = ms912x_read_byte(ms912x, MS912X_REG_CHIP_ID);
	if (ret < 0)
		return ret;
	signature[0] = ret;

	ret = ms912x_read_byte(ms912x, MS912X_REG_CHIP_ID + 1);
	if (ret < 0)
		return ret;
	signature[1] = ret;

	ret = ms912x_read_byte(ms912x, MS912X_REG_CHIP_ID + 2);
	if (ret < 0)
		return ret;
	signature[2] = ret;

	if (signature[1] == MS912X_CHIP_ID_SIGNATURE_MSB &&
	    signature[2] == MS91XX_CHIP_ID_SIGNATURE_LSB)
		return MS912X_CUSTOM_TIMING_BASE;

	return -ENODEV;
}

static int
ms912x_decode_custom_timing(struct ms912x_custom_mode *custom_mode,
			    const struct ms912x_custom_timing_record *record)
{
	struct drm_display_mode *display_mode = &custom_mode->display_mode;
	u16 hsyncwidth = le16_to_cpu(record->hsyncwidth);
	u16 vsyncwidth = le16_to_cpu(record->vsyncwidth);
	u16 hoffset = le16_to_cpu(record->hoffset);
	u16 voffset = le16_to_cpu(record->voffset);
	u16 hactive = le16_to_cpu(record->hactive);
	u16 vactive = le16_to_cpu(record->vactive);
	u16 htotal = le16_to_cpu(record->htotal);
	u16 vtotal = le16_to_cpu(record->vtotal);
	u16 pixclk = le16_to_cpu(record->pixclk);
	u16 vfreq = le16_to_cpu(record->vfreq);
	unsigned int hblank, vblank;
	int refresh;

	if (!hactive || hactive % 2 || hactive > MS912X_MAX_WIDTH ||
	    !vactive || vactive > MS912X_MAX_HEIGHT ||
	    htotal <= hactive || vtotal <= vactive || !pixclk || !vfreq)
		return -EINVAL;

	hblank = htotal - hactive;
	vblank = vtotal - vactive;
	if (!hsyncwidth || hsyncwidth > hoffset || hoffset > hblank ||
	    !vsyncwidth || vsyncwidth > voffset || voffset > vblank)
		return -EINVAL;

	memset(display_mode, 0, sizeof(*display_mode));
	display_mode->clock = pixclk * 10;
	display_mode->hdisplay = hactive;
	display_mode->hsync_start = htotal - hoffset;
	display_mode->hsync_end = display_mode->hsync_start + hsyncwidth;
	display_mode->htotal = htotal;
	display_mode->vdisplay = vactive;
	display_mode->vsync_start = vtotal - voffset;
	display_mode->vsync_end = display_mode->vsync_start + vsyncwidth;
	display_mode->vtotal = vtotal;
	display_mode->type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
	display_mode->flags =
		record->polarity & MS912X_TIMING_POSITIVE_HSYNC ?
			DRM_MODE_FLAG_PHSYNC : DRM_MODE_FLAG_NHSYNC;
	display_mode->flags |=
		record->polarity & MS912X_TIMING_POSITIVE_VSYNC ?
			DRM_MODE_FLAG_PVSYNC : DRM_MODE_FLAG_NVSYNC;
	if (!(record->polarity & MS912X_TIMING_PROGRESSIVE))
		display_mode->flags |= DRM_MODE_FLAG_INTERLACE;

	refresh = DIV_ROUND_CLOSEST(vfreq, 100);
	if (!refresh || drm_mode_vrefresh(display_mode) != refresh)
		return -EINVAL;

	drm_mode_set_name(display_mode);
	custom_mode->mode.width = hactive;
	custom_mode->mode.height = vactive;
	custom_mode->mode.hz = refresh;
	custom_mode->mode.mode = record->vic;

	return 0;
}

/*
 * Fills in up to MS912X_MAX_CUSTOM_MODES modes. If this returns an error, some
 * may be missing.
 */
int ms912x_read_custom_timing(struct ms912x_device *ms912x,
			      struct ms912x_custom_mode *modes,
			      unsigned int *num_modes)
{
	struct ms912x_custom_timing_record record;
	unsigned int num_records, i;
	int error = 0;
	u8 marker[7];
	int base, ret;

	*num_modes = 0;

	base = ms912x_custom_timing_base(ms912x);
	if (base < 0)
		return base;

	ret = ms912x_read_flash(ms912x, base, marker, sizeof(marker));
	if (ret)
		return ret;

	if (!memcmp(marker, "modify1", sizeof(marker)))
		num_records = 1;
	else if (!memcmp(marker, "modify2", sizeof(marker)))
		num_records = MS912X_MAX_CUSTOM_MODES;
	else
		return 0;

	for (i = 0; i < num_records; i++) {
		ret = ms912x_read_flash(ms912x,
					base + MS912X_CUSTOM_TIMING_OFFSET +
						i * MS912X_CUSTOM_TIMING_STRIDE,
					&record, sizeof(record));
		if (!ret)
			ret = ms912x_decode_custom_timing(&modes[*num_modes],
							  &record);
		if (ret)
			error = ret;
		else
			(*num_modes)++;
	}

	return error;
}

static int ms912x_write_6_bytes(struct ms912x_device *ms912x,
				u8 address, const void *data)
{
	struct ms912x_write_request request = {
		.type = MS912X_REQ_TYPE_WRITE_6_BYTES,
		.addr = address,
	};

	memcpy(request.data, data, sizeof(request.data));
	return ms912x_control(ms912x, &request, false);
}

int ms912x_power_on(struct ms912x_device *ms912x)
{
	u8 data[6];

	memset(data, 0, sizeof(data));
	data[0] = 0x01;
	data[1] = 0x02;

	return ms912x_write_6_bytes(ms912x, MS912X_CMD_POWER, data);
}

int ms912x_power_off(struct ms912x_device *ms912x)
{
	u8 data[6];

	memset(data, 0, sizeof(data));

	return ms912x_write_6_bytes(ms912x, MS912X_CMD_POWER, data);
}

int ms912x_set_resolution(struct ms912x_device *ms912x,
			  const struct ms912x_mode *mode)
{
	int ret;
	u8 data[6];
	struct ms912x_resolution_request resolution_request;
	struct ms912x_mode_request mode_request;

	int width = mode->width;
	int height = mode->height;
	int mode_num = mode->mode;

	/* Sequence obtained from Windows USB captures */
	memset(data, 0, sizeof(data));
	data[0] = 0;
	ret = ms912x_write_6_bytes(ms912x, MS912X_CMD_UNKNOWN2, data);
	if (ret < 0)
		return ret;

	ret = ms912x_read_byte(ms912x, MS912X_REG_MODE_SEQUENCE_0);
	if (ret < 0)
		return ret;
	ret = ms912x_read_byte(ms912x, MS912X_REG_MODE_SEQUENCE_1);
	if (ret < 0)
		return ret;
	ret = ms912x_read_byte(ms912x, MS912X_REG_MODE_SEQUENCE_2);
	if (ret < 0)
		return ret;

	memset(data, 0, sizeof(data));
	data[0] = 0x03;
	ret = ms912x_write_6_bytes(ms912x, MS912X_CMD_UNKNOWN1, data);
	if (ret < 0)
		return ret;

	/* Write resolution */
	resolution_request.width = cpu_to_be16(width);
	resolution_request.height = cpu_to_be16(height);
	resolution_request.pixel_format = MS912X_PIXFMT_UYVY;
	resolution_request.byte_select = MS912X_BYTE_SELECT_UYVY;
	ret = ms912x_write_6_bytes(ms912x, MS912X_CMD_RESOLUTION,
				   &resolution_request);
	if (ret < 0)
		return ret;

	/* Write mode */
	mode_request.mode = mode_num;
	mode_request.pixel_format = 0x01;
	mode_request.width = cpu_to_be16(width);
	mode_request.height = cpu_to_be16(height);
	ret = ms912x_write_6_bytes(ms912x, MS912X_CMD_MODE, &mode_request);
	if (ret < 0)
		return ret;

	memset(data, 0, sizeof(data));
	data[0] = 1;
	ret = ms912x_write_6_bytes(ms912x, MS912X_CMD_UNKNOWN2, data);
	if (ret < 0)
		return ret;

	memset(data, 0, sizeof(data));
	data[0] = 1;
	ret = ms912x_write_6_bytes(ms912x, MS912X_CMD_OUTPUT_ENABLE, data);
	if (ret < 0)
		return ret;

	return 0;
}
