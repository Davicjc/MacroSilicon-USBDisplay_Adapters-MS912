// SPDX-License-Identifier: GPL-2.0-only

#include <asm/byteorder.h>
#include <linux/align.h>
#include <linux/container_of.h>
#include <linux/dma-direction.h>
#include <linux/iosys-map.h>
#include <linux/jiffies.h>
#include <linux/limits.h>
#include <linux/math.h>
#include <linux/minmax.h>
#include <linux/mutex.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/timer.h>
#include <linux/unaligned.h>
#include <linux/usb.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>

#include <drm/drm_cache.h>
#include <drm/drm_format_helper.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_print.h>

#include "ms912x.h"

static void ms912x_request_timeout(struct timer_list *t)
{
	struct ms912x_usb_request *request = timer_container_of(request, t, timer);

	usb_sg_cancel(&request->sgr);
}

static const u8 ms912x_end_of_buffer[] = { 0xff, 0xc0, 0x00, 0x00,
				    0x00, 0x00, 0x00, 0x00 };

void ms912x_clear_rect(struct drm_rect *rect)
{
	rect->x1 = INT_MAX;
	rect->y1 = INT_MAX;
	rect->x2 = 0;
	rect->y2 = 0;
}

static void ms912x_add_dirty(struct ms912x_device *ms912x,
			     const struct drm_rect *rect)
{
	struct drm_rect *dirty = &ms912x->dirty_rect;

	dirty->x1 = min(dirty->x1, rect->x1);
	dirty->y1 = min(dirty->y1, rect->y1);
	dirty->x2 = max(dirty->x2, rect->x2);
	dirty->y2 = max(dirty->y2, rect->y2);
}

static void ms912x_xrgb_to_yuv422_line(u8 *transfer_buffer,
				       const __le32 *temp_buffer, size_t width);

/* The colours of the pointer are already multiplied by its alpha */
static __le32 ms912x_blend(__le32 picture, __le32 pointer)
{
	u32 below = le32_to_cpu(picture), above = le32_to_cpu(pointer);
	u32 colour, result = 0, rest = 255 - (above >> 24);
	int shift;

	for (shift = 0; shift < 24; shift += 8) {
		colour = ((above >> shift) & 0xff) +
			 DIV_ROUND_CLOSEST(((below >> shift) & 0xff) * rest, 255);
		result |= min_t(u32, colour, 255) << shift;
	}
	return cpu_to_le32(result);
}

/* Adds the mouse pointer to the converted picture of rect */
static void ms912x_draw_cursor(struct ms912x_device *ms912x, u8 *picture,
			       const struct drm_rect *rect)
{
	const struct drm_rect *cursor = &ms912x->cursor_rect;
	struct drm_rect part = *cursor;
	__le32 line[MS912X_CURSOR_SIZE + 2];
	const __le32 *shadow, *image;
	int x, y, offset;

	/* Like rect, consist of complete pairs of pixels */
	part.x1 = ALIGN_DOWN(part.x1, 2);
	part.x2 = ALIGN(part.x2, 2);
	if (!drm_rect_intersect(&part, rect))
		return;

	for (y = part.y1; y < part.y2; y++) {
		shadow = ms912x->shadow + y * MS912X_SHADOW_PITCH;
		image = ms912x->cursor + (y - cursor->y1) * MS912X_CURSOR_SIZE;
		for (x = part.x1; x < part.x2; x++)
			line[x - part.x1] =
				x >= cursor->x1 && x < cursor->x2 ?
				ms912x_blend(shadow[x], image[x - cursor->x1]) :
				shadow[x];

		offset = (y - rect->y1) * drm_rect_width(rect) +
			 part.x1 - rect->x1;
		ms912x_xrgb_to_yuv422_line(picture + offset * 2, line,
					   drm_rect_width(&part));
	}
}

/* Converts rect from the shadow buffer into a frame update. Returns its size. */
static size_t ms912x_fill_transfer(struct ms912x_device *ms912x, void *dst,
				   const struct drm_rect *rect)
{
	struct ms912x_frame_update_header *header = dst;
	int y, width = drm_rect_width(rect), height = drm_rect_height(rect);
	u32 position, dimensions;

	header->marker = cpu_to_be16(0xff00);
	position = ((rect->x1 & 0xfff) << 12) | (rect->y1 & 0xfff);
	dimensions = ((width & 0xfff) << 12) | (height & 0xfff);
	put_unaligned_be24(position, header->position);
	put_unaligned_be24(dimensions, header->dimensions);
	dst += sizeof(*header);

	for (y = rect->y1; y < rect->y2; y++) {
		ms912x_xrgb_to_yuv422_line(dst, ms912x->shadow +
					   y * MS912X_SHADOW_PITCH +
					   rect->x1 * 4, width);
		dst += width * 2;
	}
	ms912x_draw_cursor(ms912x, (void *)(header + 1), rect);

	memcpy(dst, ms912x_end_of_buffer, sizeof(ms912x_end_of_buffer));
	return width * 2 * height + MS912X_FRAME_OVERHEAD;
}

#define MS912X_BULK_TIMEOUT_MS	2000	/* a full picture takes about 130 ms */
#define MS912X_BULK_TRIES	3

static int ms912x_send_request(struct ms912x_usb_request *request)
{
	struct ms912x_device *ms912x = request->ms912x;
	struct usb_device *usbdev;
	struct usb_sg_request *sgr = &request->sgr;
	struct sg_table *transfer_sgt = &request->transfer_sgt;
	int ret;

	usbdev = ms912x_get_adapter(ms912x);
	if (!usbdev)
		return -ENODEV;

	ret = usb_sg_init(sgr, usbdev, ms912x->bulk_pipe, 0, transfer_sgt->sgl,
			  transfer_sgt->nents, request->transfer_len,
			  GFP_KERNEL);
	if (ret)
		goto put_adapter;

	mod_timer(&request->timer,
		  jiffies + msecs_to_jiffies(MS912X_BULK_TIMEOUT_MS));
	usb_sg_wait(sgr);

	if (!timer_delete_sync(&request->timer))
		ret = -ETIMEDOUT;
	else if (sgr->status < 0)
		ret = sgr->status;
	else if (sgr->bytes != request->transfer_len)
		ret = -EIO;

	if (ret == -EPIPE && usb_clear_halt(usbdev, ms912x->bulk_pipe))
		ret = -ETIMEDOUT;

put_adapter:
	ms912x_put_adapter(ms912x);
	return ret;
}

/*
 * Sends damage accumulated in the shadow buffer until there is none left.
 * Damage arriving during a transfer is merged and sent by the next loop, so
 * nothing is dropped and the compositor never waits on USB.
 * After a failed transfer it isn't known what the device shows, so everything
 * is sent again. If that doesn't help, hpd_work has to look after the adapter.
 */
static void ms912x_request_work(struct work_struct *work)
{
	struct ms912x_usb_request *request =
		container_of(work, struct ms912x_usb_request, work);
	struct ms912x_device *ms912x = request->ms912x;
	struct drm_rect rect;
	int ret, tries = MS912X_BULK_TRIES;

	for (;;) {
		/* ms912x_stop() clears this first, and then waits for us */
		if (!READ_ONCE(ms912x->ready))
			return;

		mutex_lock(&ms912x->shadow_lock);
		/*
		 * The device double buffers, so also resend the last rect.
		 * UYVY stores pixels in pairs, so expand to complete pairs.
		 */
		rect.x1 = ALIGN_DOWN(min(ms912x->dirty_rect.x1,
					 ms912x->sent_rect.x1), 2);
		rect.y1 = min(ms912x->dirty_rect.y1, ms912x->sent_rect.y1);
		rect.x2 = min_t(int, ALIGN(max(ms912x->dirty_rect.x2,
					       ms912x->sent_rect.x2), 2),
				ms912x->width);
		rect.y2 = min(max(ms912x->dirty_rect.y2, ms912x->sent_rect.y2),
			      ms912x->height);
		if (!ms912x->shadow_valid ||
		    !drm_rect_visible(&ms912x->dirty_rect) ||
		    !drm_rect_visible(&rect)) {
			mutex_unlock(&ms912x->shadow_lock);
			return;
		}
		ms912x->sent_rect = ms912x->dirty_rect;
		ms912x_clear_rect(&ms912x->dirty_rect);

		request->transfer_len = ms912x_fill_transfer(
			ms912x, request->transfer_buffer, &rect);
		mutex_unlock(&ms912x->shadow_lock);

		ret = ms912x_send_request(request);
		if (!ret) {
			tries = MS912X_BULK_TRIES;
			continue;
		}

		if (ret == -ENODEV || ret == -ESHUTDOWN)
			tries = 1;	/* unplugged */
		else
			drm_err_ratelimited(&ms912x->drm,
					    "failed to send framebuffer: %d\n",
					    ret);
		if (ret == -ETIMEDOUT || !--tries) {
			ms912x_set_ready(ms912x, false);
			return;
		}

		mutex_lock(&ms912x->shadow_lock);
		drm_rect_init(&ms912x->dirty_rect, 0, 0, ms912x->width,
			      ms912x->height);
		ms912x->sent_rect = ms912x->dirty_rect;
		mutex_unlock(&ms912x->shadow_lock);
	}
}

void ms912x_free_request(struct ms912x_usb_request *request)
{
	if (!request->transfer_buffer)
		return;

	timer_shutdown_sync(&request->timer);
	sg_free_table(&request->transfer_sgt);
	vfree(request->transfer_buffer);
	request->transfer_buffer = NULL;
}

int ms912x_init_request(struct ms912x_device *ms912x,
			struct ms912x_usb_request *request, size_t len)
{
	int ret;
	unsigned int i, num_pages;
	void *data;
	struct page **pages;
	void *ptr;

	data = vmalloc_32(len);
	if (!data)
		return -ENOMEM;

	num_pages = DIV_ROUND_UP(len, PAGE_SIZE);
	pages = kmalloc_array(num_pages, sizeof(struct page *), GFP_KERNEL);
	if (!pages) {
		ret = -ENOMEM;
		goto err_vfree;
	}

	for (i = 0, ptr = data; i < num_pages; i++, ptr += PAGE_SIZE)
		pages[i] = vmalloc_to_page(ptr);
	ret = sg_alloc_table_from_pages(&request->transfer_sgt, pages,
					num_pages, 0, len, GFP_KERNEL);
	kfree(pages);
	if (ret)
		goto err_vfree;

	request->transfer_buffer = data;
	request->ms912x = ms912x;

	timer_setup(&request->timer, ms912x_request_timeout, 0);
	INIT_WORK(&request->work, ms912x_request_work);
	return 0;

err_vfree:
	vfree(data);
	return ret;
}

static inline unsigned int ms912x_rgb_to_y(unsigned int r, unsigned int g,
					   unsigned int b)
{
	const unsigned int luma = (16 << 16) + 16763 * r + 32904 * g + 6391 * b;

	return luma >> 16;
}

static inline unsigned int ms912x_rgb_to_u(unsigned int r, unsigned int g,
					   unsigned int b)
{
	const unsigned int u = (128 << 16) - 9676 * r - 18996 * g + 28672 * b;

	return u >> 16;
}

static inline unsigned int ms912x_rgb_to_v(unsigned int r, unsigned int g,
					   unsigned int b)
{
	const unsigned int v = (128 << 16) + 28672 * r - 24009 * g - 4663 * b;

	return v >> 16;
}

static void ms912x_xrgb_to_yuv422_line(u8 *transfer_buffer,
				       const __le32 *temp_buffer, size_t width)
{
	unsigned int i, dst_offset = 0;
	unsigned int pixel1, pixel2;
	unsigned int r1, g1, b1, r2, g2, b2;
	unsigned int v, y1, u, y2;

	for (i = 0; i < width; i += 2) {
		pixel1 = le32_to_cpup(&temp_buffer[i]);
		pixel2 = le32_to_cpup(&temp_buffer[i + 1]);

		r1 = (pixel1 >> 16) & 0xff;
		g1 = (pixel1 >> 8) & 0xff;
		b1 = pixel1 & 0xff;
		r2 = (pixel2 >> 16) & 0xff;
		g2 = (pixel2 >> 8) & 0xff;
		b2 = pixel2 & 0xff;

		y1 = ms912x_rgb_to_y(r1, g1, b1);
		y2 = ms912x_rgb_to_y(r2, g2, b2);

		v = (ms912x_rgb_to_v(r1, g1, b1) +
		     ms912x_rgb_to_v(r2, g2, b2)) /
		    2;
		u = (ms912x_rgb_to_u(r1, g1, b1) +
		     ms912x_rgb_to_u(r2, g2, b2)) /
		    2;

		transfer_buffer[dst_offset++] = u;
		transfer_buffer[dst_offset++] = y1;
		transfer_buffer[dst_offset++] = v;
		transfer_buffer[dst_offset++] = y2;
	}
}

/*
 * Framebuffers imported from another GPU (reverse PRIME) are usually mapped
 * write-combined, where plain CPU loads are very slow. drm_memcpy_from_wc()
 * uses streaming loads for the 16 byte aligned part; copy the tail normally.
 */
static void ms912x_copy_line_from_fb(void *dst, const struct iosys_map *row,
				     size_t offset, size_t len)
{
	struct iosys_map dst_map = IOSYS_MAP_INIT_VADDR(dst);
	struct iosys_map src_map = IOSYS_MAP_INIT_OFFSET(row, offset);
	size_t fast = round_down(len, MS912X_WC_COPY_ALIGN);

	if (fast)
		drm_memcpy_from_wc(&dst_map, &src_map, fast);
	if (len > fast)
		iosys_map_memcpy_from(dst + fast, row, offset + fast,
				      len - fast);
}

/*
 * Copies damage into the shadow buffer and marks what really changed as dirty.
 * Clients often report the whole window as damaged for a few changed pixels,
 * and every byte counts on USB 2.
 * If this fails, for example because a signal interrupts Xorg while it waits
 * for the other GPU, hpd_work soon repeats it for the whole screen.
 */
void ms912x_fb_send_rect(struct drm_framebuffer *fb, const struct iosys_map *map,
			struct drm_format_conv_state *fmtcnv_state,
			struct drm_rect *rect)
{
	struct ms912x_device *ms912x = to_ms912x(fb->dev);
	struct drm_rect changed;
	struct iosys_map fb_map;
	__le32 *line, *old;
	int y, l, r, width;

	if (ms912x->missed)
		drm_rect_init(rect, 0, 0, ms912x->width, ms912x->height);

	/*
	 * Start on a 16 byte boundary so drm_memcpy_from_wc() can use its
	 * streaming load path. Extra pixels are filtered out by the shadow
	 * comparison below.
	 */
	rect->x1 = ALIGN_DOWN(rect->x1, MS912X_WC_COPY_ALIGN / 4);
	rect->x2 = min(rect->x2, ms912x->width);
	rect->y2 = min(rect->y2, ms912x->height);
	width = drm_rect_width(rect);
	if (width <= 0)
		return;

	line = drm_format_conv_state_reserve(fmtcnv_state,
					     width * sizeof(*line), GFP_KERNEL);
	if (!line || drm_gem_fb_begin_cpu_access(fb, DMA_FROM_DEVICE)) {
		WRITE_ONCE(ms912x->missed, true);
		return;
	}

	ms912x_clear_rect(&changed);
	mutex_lock(&ms912x->shadow_lock);
	fb_map = IOSYS_MAP_INIT_OFFSET(map, rect->y1 * fb->pitches[0]);
	for (y = rect->y1; y < rect->y2; y++) {
		ms912x_copy_line_from_fb(line, &fb_map, rect->x1 * 4,
					 width * 4);
		iosys_map_incr(&fb_map, fb->pitches[0]);
		old = ms912x->shadow + y * MS912X_SHADOW_PITCH + rect->x1 * 4;

		/* After a mode set the device content is unknown, send all. */
		if (ms912x->shadow_valid) {
			if (!memcmp(line, old, width * 4))
				continue;
			for (l = 0; line[l] == old[l]; l++)
				;
			for (r = width; line[r - 1] == old[r - 1]; r--)
				;
		} else {
			l = 0;
			r = width;
		}

		memcpy(old + l, line + l, (r - l) * 4);
		changed.x1 = min(changed.x1, rect->x1 + l);
		changed.x2 = max(changed.x2, rect->x1 + r);
		changed.y1 = min(changed.y1, y);
		changed.y2 = y + 1;
	}
	ms912x->shadow_valid = true;
	WRITE_ONCE(ms912x->missed, false);

	ms912x_add_dirty(ms912x, &changed);
	mutex_unlock(&ms912x->shadow_lock);

	drm_gem_fb_end_cpu_access(fb, DMA_FROM_DEVICE);
}

/* Moves, changes or, if the new state has none, removes the mouse pointer */
void ms912x_set_cursor(struct ms912x_device *ms912x,
		       const struct drm_plane_state *state,
		       const struct iosys_map *map)
{
	struct drm_framebuffer *fb = state->fb;
	__le32 line[MS912X_CURSOR_SIZE], *image;
	struct drm_rect rect;
	bool changed;
	size_t len;
	int y;

	ms912x_clear_rect(&rect);
	if (state->visible) {
		/* If this fails, hpd_work soon repeats it */
		if (drm_gem_fb_begin_cpu_access(fb, DMA_FROM_DEVICE)) {
			WRITE_ONCE(ms912x->cursor_missed, true);
			return;
		}
		rect = state->dst;
	}

	mutex_lock(&ms912x->shadow_lock);
	/* Some desktops set the same pointer again with every picture */
	changed = !drm_rect_equals(&rect, &ms912x->cursor_rect);
	for (y = 0; y < drm_rect_height(&rect); y++) {
		len = drm_rect_width(&rect) * sizeof(*line);
		iosys_map_memcpy_from(
			line, map,
			((state->src.y1 >> 16) + y) * fb->pitches[0] +
				(state->src.x1 >> 16) * sizeof(*line),
			len);
		image = ms912x->cursor + y * MS912X_CURSOR_SIZE;
		if (memcmp(image, line, len)) {
			memcpy(image, line, len);
			changed = true;
		}
	}
	if (changed) {
		ms912x_add_dirty(ms912x, &ms912x->cursor_rect);
		ms912x->cursor_rect = rect;
		ms912x_add_dirty(ms912x, &ms912x->cursor_rect);
	}
	WRITE_ONCE(ms912x->cursor_missed, false);
	mutex_unlock(&ms912x->shadow_lock);

	if (state->visible)
		drm_gem_fb_end_cpu_access(fb, DMA_FROM_DEVICE);
}
