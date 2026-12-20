// Copyright 2018 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <assert.h>
#include <memory.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "aura-shell.h"
#include "fractional-scale-v1.h"
#include "keyboard-shortcuts-inhibit-unstable-v1.h"
#include "linux-dmabuf-unstable-v1.h"
#include "viewporter.h"
#include "xdg-shell.h"
#include "virtio-gpu-metadata-v1.h"
#include <wayland-client-core.h>
#include <wayland-client-protocol.h>
#include <wayland-client.h>

// BTN_LEFT and friends are copied from linux/input-event-codes.h because the
// kernel headers aren't readily available in some downstream projects.
#define BTN_LEFT 0x110
#define BTN_RIGHT 0x111
#define BTN_MIDDLE 0x112

#define DEFAULT_SCALE 2
#define MAX_BUFFER_COUNT 64
#define EVENT_BUF_SIZE 256

const uint64_t DRM_FORMAT_MOD_INVALID = 0x00ffffffffffffffULL;

const int32_t DWL_KEYBOARD_KEY_STATE_RELEASED = WL_KEYBOARD_KEY_STATE_RELEASED;
const int32_t DWL_KEYBOARD_KEY_STATE_PRESSED  = WL_KEYBOARD_KEY_STATE_PRESSED;

const uint32_t DWL_EVENT_TYPE_KEYBOARD_ENTER = 0x00;
const uint32_t DWL_EVENT_TYPE_KEYBOARD_LEAVE = 0x01;
const uint32_t DWL_EVENT_TYPE_KEYBOARD_KEY   = 0x02;
const uint32_t DWL_EVENT_TYPE_POINTER_ENTER  = 0x10;
const uint32_t DWL_EVENT_TYPE_POINTER_LEAVE  = 0x11;
const uint32_t DWL_EVENT_TYPE_POINTER_MOVE   = 0x12;
const uint32_t DWL_EVENT_TYPE_POINTER_BUTTON = 0x13;
const uint32_t DWL_EVENT_TYPE_POINTER_AXIS   = 0x14;
const uint32_t DWL_EVENT_TYPE_TOUCH_DOWN     = 0x20;
const uint32_t DWL_EVENT_TYPE_TOUCH_UP       = 0x21;
const uint32_t DWL_EVENT_TYPE_TOUCH_MOTION   = 0x22;
const uint32_t DWL_EVENT_TYPE_TOUCH_CANCEL   = 0x23;

const uint32_t DWL_SURFACE_FLAG_RECEIVE_INPUT = 1 << 0;
const uint32_t DWL_SURFACE_FLAG_HAS_ALPHA     = 1 << 1;

struct dwl_event {
	const void *surface_descriptor;
	uint32_t event_type;
	int32_t params[3];
};

struct dwl_context;

struct interfaces {
	struct dwl_context *context;
	struct wl_compositor *compositor;
	struct wl_subcompositor *subcompositor;
	struct wl_shm *shm;
	struct wl_seat *seat;
	struct zaura_shell *aura; // optional
	struct zwp_linux_dmabuf_v1 *linux_dmabuf;
	struct xdg_wm_base *xdg_wm_base;
	struct wp_viewporter *viewporter; // optional
	struct wp_fractional_scale_manager_v1 *fractional_scale_manager; // optional
	struct zwp_keyboard_shortcuts_inhibit_manager_v1 *keyboard_shortcuts_inhibit; // optional
	struct wp_virtio_gpu_metadata_v1 *virtio_gpu_metadata; // optional
};

struct output {
	struct wl_output *output;
	struct zaura_output *aura_output;
	struct dwl_context *context;
	uint32_t id;
	uint32_t current_scale;
	uint32_t device_scale_factor;
	bool internal;
};

struct input {
	struct wl_keyboard *wl_keyboard;
	struct wl_pointer *wl_pointer;
	struct wl_touch *wl_touch;
	struct wl_surface *keyboard_input_surface;
	struct wl_surface *pointer_input_surface;
	struct wl_surface *touch_input_surface;
	int32_t pointer_x;
	int32_t pointer_y;
	double scroll_accum;
};

typedef void (*dwl_error_callback_type)(const char *message);

struct dwl_context {
	struct wl_display *display;
	struct dwl_surface *surfaces[MAX_BUFFER_COUNT];
	struct dwl_dmabuf *dmabufs[MAX_BUFFER_COUNT];
	struct wl_array dmabuf_formats;
	struct interfaces ifaces;
	struct input input;
	bool output_added;
	struct output outputs[8];

	struct dwl_event event_cbuf[EVENT_BUF_SIZE];
	size_t event_read_pos;
	size_t event_write_pos;

	dwl_error_callback_type error_callback;
};

#define outputs_for_each(context, pos, output)                                 \
	for (pos = 0, output = &context->outputs[pos];                         \
	     pos < (sizeof(context->outputs) / sizeof(context->outputs[0]));   \
	     pos++, output = &context->outputs[pos])

struct dwl_dmabuf {
	uint32_t width;
	uint32_t height;
	uint32_t import_id;
	bool in_use;
	struct wl_buffer *buffer;
	struct dwl_context *context;
};

struct dwl_surface {
	struct dwl_context *context;
	struct wl_surface *wl_surface;
	struct zaura_surface *aura;
	struct xdg_surface *xdg_surface;
	struct xdg_toplevel *xdg_toplevel;
	struct wp_viewport *viewport;
	struct wp_fractional_scale_v1 *fractional_scale;
	struct dwl_surface *parent;
	struct wp_virtio_gpu_surface_metadata_v1 *virtio_gpu_surface_metadata;
	struct zwp_keyboard_shortcuts_inhibitor_v1 *shortcuts_inhibitor; // optional
	struct wl_subsurface *subsurface;
	uint32_t width;
	uint32_t height;
	uint32_t surface_id;
	double scale;
	bool has_preferred_scale;
	int32_t window_width;
	int32_t window_height;
	int32_t pending_window_width;
	int32_t pending_window_height;
	int32_t dest_width;
	int32_t dest_height;
	bool close_requested;
	size_t buffer_count;
	uint64_t buffer_use_bit_mask;
	struct wl_buffer *buffers[0];
};

static_assert(sizeof(((struct dwl_surface *)0)->buffer_use_bit_mask) * 8 >=
		  MAX_BUFFER_COUNT,
	      "not enough bits in buffer_use_bit_mask");

static void output_geometry(void *data, struct wl_output *output, int x, int y,
			    int physical_width, int physical_height,
			    int subpixel, const char *make, const char *model,
			    int transform)
{
	(void)data;
	(void)output;
	(void)x;
	(void)y;
	(void)physical_width;
	(void)physical_height;
	(void)subpixel;
	(void)make;
	(void)model;
	(void)transform;
}

static void output_mode(void *data, struct wl_output *output, uint32_t flags,
			int width, int height, int refresh)
{
	(void)data;
	(void)output;
	(void)flags;
	(void)width;
	(void)height;
	(void)refresh;
}

static void output_done(void *data, struct wl_output *output)
{
	(void)data;
	(void)output;
}

static void output_scale(void *data, struct wl_output *wl_output,
			 int32_t scale_factor)
{
	(void)wl_output;
	struct output *output = (struct output *)data;
	struct dwl_context *context = output->context;

	// If the aura interface is available, we prefer the scale factor
	// reported by that.
	if (context->ifaces.aura)
		return;

	output->current_scale = 1000 * scale_factor;
}

static const struct wl_output_listener output_listener = {
    .geometry = output_geometry,
    .mode = output_mode,
    .done = output_done,
    .scale = output_scale};

static void aura_output_scale(void *data, struct zaura_output *aura_output,
			      uint32_t flags, uint32_t scale)
{
	(void)aura_output;
	struct output *output = (struct output *)data;
	if (flags & ZAURA_OUTPUT_SCALE_PROPERTY_CURRENT) {
		output->current_scale = scale;
	}
}

static void aura_output_connection(void *data, struct zaura_output *aura_output,
				   uint32_t connection)
{
	(void)aura_output;
	struct output *output = (struct output *)data;
	output->internal = connection == ZAURA_OUTPUT_CONNECTION_TYPE_INTERNAL;
}

static void aura_output_device_scale_factor(void *data,
					    struct zaura_output *aura_output,
					    uint32_t device_scale_factor)
{
	(void)aura_output;
	struct output *output = (struct output *)data;
	output->device_scale_factor = device_scale_factor;
}

static const struct zaura_output_listener aura_output_listener = {
    .scale = aura_output_scale,
    .connection = aura_output_connection,
    .device_scale_factor = aura_output_device_scale_factor};

static void xdg_wm_base_ping(void *data, struct xdg_wm_base *xdg_wm_base,
			     uint32_t serial)
{
	(void)data;
	xdg_wm_base_pong(xdg_wm_base, serial);
}

static const struct xdg_wm_base_listener xdg_wm_base_listener = {
	.ping = xdg_wm_base_ping,
};


static void wl_keyboard_keymap(void *data, struct wl_keyboard *wl_keyboard,
			       uint32_t format, int32_t fd, uint32_t size)
{
	struct dwl_context *context = (struct dwl_context*)data;
	(void)wl_keyboard;
	(void)fd;
	(void)size;
	if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
		context->error_callback("wl_keyboard: invalid keymap format");
	}
}

static void dwl_context_push_event(struct dwl_context *self,
				   struct dwl_event *event)
{
	if (!self)
		return;

	memcpy(self->event_cbuf + self->event_write_pos, event,
	       sizeof(struct dwl_event));

	if (++self->event_write_pos == EVENT_BUF_SIZE)
		self->event_write_pos = 0;
}

/*
 * Presentation scale is the number of physical output pixels per logical
 * pixel. The fractional-scale protocol is authoritative when the compositor
 * offers it (niri reports 1.5 for a 1.5-scaled output); the integer
 * wl_output scale is the historical fallback and would give 2.
 */
static double dwl_surface_presentation_scale(const struct dwl_surface *surface)
{
	return surface->scale > 0 ? surface->scale : DEFAULT_SCALE;
}

/*
 * Present the fixed guest scanout in a toplevel window while preserving its
 * aspect ratio. k is the physical-pixels-per-buffer-pixel factor:
 *   - no configure size yet: k = 1, i.e. one buffer pixel per physical pixel
 *     (1707x960 logical for a 2560x1440 scanout on a 1.5 output);
 *   - with a window size: fit the largest such image into the window, so
 *     maximizing or going fullscreen upscales the guest instead of leaving
 *     black bars. The guest resolution never changes.
 */
static void dwl_surface_apply_destination(struct dwl_surface *surface)
{
	if (!surface->xdg_toplevel || !surface->viewport || !surface->width ||
	    !surface->height)
		return;

	double scale = dwl_surface_presentation_scale(surface);
	double k = 1.0;

	if (surface->window_width > 0 && surface->window_height > 0) {
		double kx = surface->window_width * scale / surface->width;
		double ky = surface->window_height * scale / surface->height;
		k = kx < ky ? kx : ky;
	}

	int32_t dest_width = (int32_t)(surface->width * k / scale + 0.5);
	int32_t dest_height = (int32_t)(surface->height * k / scale + 0.5);
	if (dest_width < 1)
		dest_width = 1;
	if (dest_height < 1)
		dest_height = 1;

	if (dest_width == surface->dest_width &&
	    dest_height == surface->dest_height)
		return;

	surface->dest_width = dest_width;
	surface->dest_height = dest_height;
	wp_viewport_set_destination(surface->viewport, dest_width, dest_height);

	/* Surface-local coordinates now span dest_width x dest_height. */
	struct wl_region *region = wl_compositor_create_region(
	    surface->context->ifaces.compositor);
	if (region) {
		wl_region_add(region, 0, 0, dest_width, dest_height);
		wl_surface_set_input_region(surface->wl_surface, region);
		wl_region_destroy(region);
	}

	fprintf(stderr,
		"gpu display: buffer=%ux%u window=%dx%d dest=%dx%d scale=%.3f k=%.4f\n",
		surface->width, surface->height, surface->window_width,
		surface->window_height, dest_width, dest_height, scale, k);
}

/*
 * Damage the whole surface in surface-local coordinates. With wp_viewport the
 * surface is dest_width x dest_height, while the buffer is width x height;
 * damaging width x height leaves the right/bottom of an upscaled surface stale
 * (1080p guest in a 1440p window) until a pointer or guest update happens to
 * damage those pixels. Fall back to the buffer size before the first
 * configure/viewport destination is known.
 */
static void dwl_surface_damage_full(struct dwl_surface *surface)
{
	int32_t damage_width =
		surface->dest_width > 0 ? surface->dest_width : (int32_t)surface->width;
	int32_t damage_height =
		surface->dest_height > 0 ? surface->dest_height : (int32_t)surface->height;

	if (damage_width > 0 && damage_height > 0)
		wl_surface_damage(surface->wl_surface, 0, 0, damage_width,
				  damage_height);
}

static void fractional_scale_preferred_scale(
    void *data, struct wp_fractional_scale_v1 *fractional_scale, uint32_t scale)
{
	(void)fractional_scale;
	struct dwl_surface *surface = (struct dwl_surface *)data;

	if (!scale)
		return;

	// wp_fractional_scale_v1.preferred_scale is in 1/120 units:
	// 120 = 1.0, 180 = 1.5, 360 = 3.0.
	surface->scale = scale / 120.0;
	surface->has_preferred_scale = true;
	dwl_surface_apply_destination(surface);
	/* The destination may have changed with the output scale; repaint it. */
	dwl_surface_damage_full(surface);
	wl_surface_commit(surface->wl_surface);
}

static const struct wp_fractional_scale_v1_listener fractional_scale_listener = {
    .preferred_scale = fractional_scale_preferred_scale};

/*
 * A dwl surface is shown at surface->width / surface->scale logical pixels (through
 * wp_viewport or wl_surface_set_buffer_scale), so Wayland pointer and touch
 * coordinates are in that smaller space while the guest expects buffer pixels.
 */
static struct dwl_surface *dwl_context_surface_for_wl_surface(struct dwl_context *self,
							      struct wl_surface *wl_surface)
{
	size_t i;

	for (i = 0; i < MAX_BUFFER_COUNT; i++) {
		if (self->surfaces[i] && self->surfaces[i]->wl_surface == wl_surface)
			return self->surfaces[i];
	}

	return NULL;
}

static double dwl_surface_input_scale(const struct dwl_surface *surface,
				      bool vertical)
{
	uint32_t buffer = vertical ? surface->height : surface->width;
	int32_t dest = vertical ? surface->dest_height : surface->dest_width;

	if (dest > 0)
		return (double)buffer / dest;

	return surface->scale > 0 ? surface->scale : 1.0;
}

static int32_t dwl_surface_coord(struct dwl_context *self, struct wl_surface *wl_surface,
				 wl_fixed_t value, bool vertical)
{
	struct dwl_surface *surface = dwl_context_surface_for_wl_surface(self, wl_surface);
	double scale = surface ? dwl_surface_input_scale(surface, vertical) : 1.0;
	double scaled = wl_fixed_to_double(value) * scale;
	int32_t limit, coord;

	if (!surface)
		return (int32_t)scaled;

	limit = (int32_t)(vertical ? surface->height : surface->width) - 1;
	coord = (int32_t)(scaled + 0.5);
	if (coord < 0)
		coord = 0;
	if (coord > limit)
		coord = limit;

	return coord;
}

static void wl_touch_down(void *data, struct wl_touch *wl_touch, uint32_t serial,
			  uint32_t time, struct wl_surface *surface, int32_t id,
			  wl_fixed_t x, wl_fixed_t y)
{
	struct dwl_context *context = (struct dwl_context *)data;
	struct dwl_event event = {0};

	(void)wl_touch;
	(void)serial;
	(void)time;

	context->input.touch_input_surface = surface;
	event.surface_descriptor = surface;
	event.event_type = DWL_EVENT_TYPE_TOUCH_DOWN;
	event.params[0] = id;
	event.params[1] = dwl_surface_coord(context, surface, x, false);
	event.params[2] = dwl_surface_coord(context, surface, y, true);
	dwl_context_push_event(context, &event);
}

static void wl_touch_up(void *data, struct wl_touch *wl_touch, uint32_t serial,
			uint32_t time, int32_t id)
{
	struct dwl_context *context = (struct dwl_context *)data;
	struct dwl_event event = {0};

	(void)wl_touch;
	(void)serial;
	(void)time;

	event.surface_descriptor = context->input.touch_input_surface;
	event.event_type = DWL_EVENT_TYPE_TOUCH_UP;
	event.params[0] = id;
	dwl_context_push_event(context, &event);
}

static void wl_touch_motion(void *data, struct wl_touch *wl_touch, uint32_t time,
			    int32_t id, wl_fixed_t x, wl_fixed_t y)
{
	struct dwl_context *context = (struct dwl_context *)data;
	struct dwl_event event = {0};

	(void)wl_touch;
	(void)time;

	struct wl_surface *surface = context->input.touch_input_surface;

	event.surface_descriptor = surface;
	event.event_type = DWL_EVENT_TYPE_TOUCH_MOTION;
	event.params[0] = id;
	event.params[1] = dwl_surface_coord(context, surface, x, false);
	event.params[2] = dwl_surface_coord(context, surface, y, true);
	dwl_context_push_event(context, &event);
}

static void wl_touch_frame(void *data, struct wl_touch *wl_touch)
{
	(void)data;
	(void)wl_touch;
}

static void wl_touch_cancel(void *data, struct wl_touch *wl_touch)
{
	struct dwl_context *context = (struct dwl_context *)data;
	struct dwl_event event = {0};

	(void)wl_touch;

	event.event_type = DWL_EVENT_TYPE_TOUCH_CANCEL;
	event.params[0] = -1;
	dwl_context_push_event(context, &event);
}

static const struct wl_touch_listener wl_touch_listener = {
	.down = wl_touch_down,
	.up = wl_touch_up,
	.motion = wl_touch_motion,
	.frame = wl_touch_frame,
	.cancel = wl_touch_cancel,
};

static void wl_keyboard_enter(void *data, struct wl_keyboard *wl_keyboard,
			      uint32_t serial, struct wl_surface *surface,
			      struct wl_array *keys)
{
	(void)wl_keyboard;
	(void)serial;
	(void)surface;
	struct dwl_context *context = (struct dwl_context*)data;
	struct input *input = &context->input;
	uint32_t *key;
	struct dwl_event event = {0};
	input->keyboard_input_surface = surface;
	wl_array_for_each(key, keys) {
		event.surface_descriptor = input->keyboard_input_surface;
		event.event_type = DWL_EVENT_TYPE_KEYBOARD_KEY;
		event.params[0] = (int32_t)*key;
		event.params[1] = DWL_KEYBOARD_KEY_STATE_PRESSED;
		dwl_context_push_event(context, &event);
	}
}

static void wl_keyboard_key(void *data, struct wl_keyboard *wl_keyboard,
			    uint32_t serial, uint32_t time, uint32_t key,
			    uint32_t state)
{
	struct dwl_context *context = (struct dwl_context*)data;
	struct input *input = &context->input;
	(void)wl_keyboard;
	(void)serial;
	(void)time;
	struct dwl_event event = {0};
	event.surface_descriptor = input->keyboard_input_surface;
	event.event_type = DWL_EVENT_TYPE_KEYBOARD_KEY;
	event.params[0] = (int32_t)key;
	event.params[1] = state;
	dwl_context_push_event(context, &event);
}

static void wl_keyboard_leave(void *data, struct wl_keyboard *wl_keyboard,
			      uint32_t serial, struct wl_surface *surface)
{
	struct dwl_context *context = (struct dwl_context*)data;
	struct input *input = &context->input;
	struct dwl_event event = {0};
	(void)wl_keyboard;
	(void)serial;
	(void)surface;

	event.surface_descriptor = input->keyboard_input_surface;
	event.event_type = DWL_EVENT_TYPE_KEYBOARD_LEAVE;
	dwl_context_push_event(context, &event);

	input->keyboard_input_surface = NULL;
}

static void wl_keyboard_modifiers(void *data, struct wl_keyboard *wl_keyboard,
				  uint32_t serial, uint32_t mods_depressed,
				  uint32_t mods_latched, uint32_t mods_locked,
				  uint32_t group)
{
	(void)data;
	(void)wl_keyboard;
	(void)serial;
	(void)mods_depressed;
	(void)mods_latched;
	(void)mods_locked;
	(void)group;
}

static void wl_keyboard_repeat_info(void *data, struct wl_keyboard *wl_keyboard,
				    int32_t rate, int32_t delay)
{
	(void)data;
	(void)wl_keyboard;
	(void)rate;
	(void)delay;
}

static const struct wl_keyboard_listener wl_keyboard_listener = {
	.keymap = wl_keyboard_keymap,
	.enter = wl_keyboard_enter,
	.leave = wl_keyboard_leave,
	.key = wl_keyboard_key,
	.modifiers = wl_keyboard_modifiers,
	.repeat_info = wl_keyboard_repeat_info,
};

static void pointer_enter_handler(void *data, struct wl_pointer *wl_pointer,
				  uint32_t serial, struct wl_surface *surface,
				  wl_fixed_t x, wl_fixed_t y)
{
	struct dwl_context *context = (struct dwl_context*)data;
	struct input *input = &context->input;
	(void)wl_pointer;
	(void)serial;

	input->pointer_input_surface = surface;
	input->pointer_x = wl_fixed_to_int(x);
	input->pointer_y = wl_fixed_to_int(y);
}

static void pointer_leave_handler(void *data, struct wl_pointer *wl_pointer,
				  uint32_t serial, struct wl_surface *surface)
{
	struct dwl_context *context = (struct dwl_context*)data;
	struct input *input = &context->input;
	(void)wl_pointer;
	(void)serial;
	(void)surface;

	input->pointer_input_surface = NULL;
}

static void pointer_motion_handler(void *data, struct wl_pointer *wl_pointer,
				   uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
	struct dwl_context *context = (struct dwl_context*)data;
	struct input *input = &context->input;
	struct dwl_event event = {0};
	(void)wl_pointer;
	(void)time;

	input->pointer_x = dwl_surface_coord(context, input->pointer_input_surface, x, false);
	input->pointer_y = dwl_surface_coord(context, input->pointer_input_surface, y, true);

	// Hover motion goes to the guest mouse device, not to the touchscreen: the
	// touchscreen is fed only by wl_touch so touch and pointer stay distinct.
	event.surface_descriptor = input->pointer_input_surface;
	event.event_type = DWL_EVENT_TYPE_POINTER_MOVE;
	event.params[0] = input->pointer_x;
	event.params[1] = input->pointer_y;
	dwl_context_push_event(context, &event);

	static unsigned motion_count;
	if (motion_count++ < 5 || motion_count % 200 == 0)
		fprintf(stderr, "gpu display: pointer move %d,%d (surface=%p)\n",
			input->pointer_x, input->pointer_y,
			input->pointer_input_surface);
}

static void pointer_button_handler(void *data, struct wl_pointer *wl_pointer,
				   uint32_t serial, uint32_t time, uint32_t button,
				   uint32_t state)
{
	struct dwl_context *context = (struct dwl_context*)data;
	struct input *input = &context->input;
	struct dwl_event event = {0};
	(void)wl_pointer;
	(void)time;
	(void)serial;

	// Forward every button the guest mouse device knows about. The old code
	// emulated a single touch from BTN_LEFT and silently dropped the rest.
	if (button != BTN_LEFT && button != BTN_RIGHT && button != BTN_MIDDLE)
		return;

	event.surface_descriptor = input->pointer_input_surface;
	event.event_type = DWL_EVENT_TYPE_POINTER_BUTTON;
	event.params[0] = (int32_t)button;
	event.params[1] = state != 0;
	event.params[2] = 0;
	dwl_context_push_event(context, &event);
	fprintf(stderr, "gpu display: pointer button 0x%x state=%u at %d,%d\n",
		button, state, input->pointer_x, input->pointer_y);
}

static void wl_pointer_frame(void *data, struct wl_pointer *wl_pointer)
{
	(void)data;
	(void)wl_pointer;
}

static void pointer_axis_handler(void *data, struct wl_pointer *wl_pointer,
				 uint32_t time, uint32_t axis, wl_fixed_t value)
{
	struct dwl_context *context = (struct dwl_context*)data;
	struct input *input = &context->input;
	struct dwl_event event = {0};
	(void)wl_pointer;
	(void)time;

	if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL)
		return;

	// One wheel click is 10 surface units, and REL_WHEEL counts clicks.
	input->scroll_accum += wl_fixed_to_double(value) / 10.0;
	int32_t clicks = (int32_t)input->scroll_accum;
	if (clicks == 0)
		return;
	input->scroll_accum -= clicks;

	event.surface_descriptor = input->pointer_input_surface;
	event.event_type = DWL_EVENT_TYPE_POINTER_AXIS;
	event.params[0] = clicks;
	dwl_context_push_event(context, &event);
	fprintf(stderr, "gpu display: pointer wheel %d\n", clicks);
}

static void wl_pointer_axis_source(void *data, struct wl_pointer *wl_pointer,
				   uint32_t axis_source)
{
	(void)data;
	(void)wl_pointer;
	(void)axis_source;
}

static void wl_pointer_axis_stop(void *data, struct wl_pointer *wl_pointer,
					uint32_t time, uint32_t axis)
{
	(void)data;
	(void)wl_pointer;
	(void)time;
	(void)axis;
}

static void wl_pointer_axis_discrete(void *data, struct wl_pointer *wl_pointer,
				     uint32_t axis, int32_t discrete)
{
	(void)data;
	(void)wl_pointer;
	(void)axis;
	(void)discrete;
}

const struct wl_pointer_listener wl_pointer_listener = {
	.enter = pointer_enter_handler,
	.leave = pointer_leave_handler,
	.motion = pointer_motion_handler,
	.button = pointer_button_handler,
	.axis = pointer_axis_handler,
	.frame = wl_pointer_frame,
	.axis_source = wl_pointer_axis_source,
	.axis_stop = wl_pointer_axis_stop,
	.axis_discrete = wl_pointer_axis_discrete,
};

static void wl_seat_capabilities(void *data, struct wl_seat *wl_seat,
				 uint32_t capabilities)
{
	struct dwl_context *context = (struct dwl_context*)data;
	struct input *input = &context->input;
	bool have_keyboard = capabilities & WL_SEAT_CAPABILITY_KEYBOARD;
	bool have_pointer = capabilities & WL_SEAT_CAPABILITY_POINTER;
	bool have_touch = capabilities & WL_SEAT_CAPABILITY_TOUCH;

	if (have_keyboard && input->wl_keyboard == NULL) {
		input->wl_keyboard = wl_seat_get_keyboard(wl_seat);
		wl_keyboard_add_listener(input->wl_keyboard, &wl_keyboard_listener, context);
	} else if (!have_keyboard && input->wl_keyboard != NULL) {
		wl_keyboard_release(input->wl_keyboard);
		input->wl_keyboard = NULL;
	}

	if (have_pointer && input->wl_pointer == NULL) {
		input->wl_pointer = wl_seat_get_pointer(wl_seat);
		wl_pointer_add_listener(input->wl_pointer, &wl_pointer_listener, context);
	} else if (!have_pointer && input->wl_pointer != NULL) {
		wl_pointer_release(input->wl_pointer);
		input->wl_pointer = NULL;
	}

	if (have_touch && input->wl_touch == NULL) {
		input->wl_touch = wl_seat_get_touch(wl_seat);
		wl_touch_add_listener(input->wl_touch, &wl_touch_listener, context);
	} else if (!have_touch && input->wl_touch != NULL) {
		wl_touch_release(input->wl_touch);
		input->wl_touch = NULL;
	}
}

static void wl_seat_name(void *data, struct wl_seat *wl_seat, const char *name)
{
	(void)data;
	(void)wl_seat;
	(void)name;
}

static const struct wl_seat_listener wl_seat_listener = {
	.capabilities = wl_seat_capabilities,
	.name = wl_seat_name,
};

static void dwl_context_output_add(struct dwl_context *context,
				   struct wl_output *wl_output, uint32_t id)
{
	size_t i;
	struct output *output;
	outputs_for_each(context, i, output)
	{
		if (output->output == NULL) {
			context->output_added = true;
			output->id = id;
			output->output = wl_output;
			output->context = context;
			output->current_scale = 1000;
			output->device_scale_factor = 1000;
			// This is a fun little hack from reveman. The idea is
			// that the first display will be internal and never get
			// removed.
			output->internal = i == 0;
			wl_output_add_listener(output->output, &output_listener,
					       output);
			return;
		}
	}
}

static void dwl_context_output_remove_destroy(struct dwl_context *context,
					      uint32_t id)
{
	size_t i;
	struct output *output;
	outputs_for_each(context, i, output)
	{
		if (output->id == id) {
			if (output->aura_output)
				zaura_output_destroy(output->aura_output);
			wl_output_destroy(output->output);
			memset(output, 0, sizeof(struct output));
			return;
		}
	}
}

static void dwl_context_output_get_aura(struct dwl_context *context)
{
	if (!context->ifaces.aura)
		return;

	size_t i;
	struct output *output;
	outputs_for_each(context, i, output)
	{
		if (output->output != NULL && output->aura_output == NULL) {
			output->aura_output = zaura_shell_get_aura_output(
			    context->ifaces.aura, output->output);
			zaura_output_add_listener(
			    output->aura_output, &aura_output_listener, output);
		}
	}
}

struct dmabuf_format_modifier {
	uint32_t fourcc;
	uint64_t modifier;
};

bool dwl_context_supports_dmabuf(struct dwl_context *ctx, uint32_t fourcc,
			  uint64_t modifier)
{
	struct dmabuf_format_modifier *entry;
	wl_array_for_each(entry, &ctx->dmabuf_formats) {
		if (entry->fourcc != fourcc)
			continue;

		// Before version 3, only format support is advertised.
		if (zwp_linux_dmabuf_v1_get_version(ctx->ifaces.linux_dmabuf) < 3)
			return true;

		if (entry->modifier == modifier)
			return true;
	}
	return false;
}

static void dmabuf_store_format(struct dwl_context *ctx, uint32_t fourcc,
			  uint64_t modifier)
{
	if (dwl_context_supports_dmabuf(ctx, fourcc, modifier))
		return;

	struct dmabuf_format_modifier *entry =
		wl_array_add(&ctx->dmabuf_formats, sizeof(*entry));

	if (!entry) {
		ctx->error_callback("failed to store dmabuf format/modifier");
		return;
	}

	entry->fourcc = fourcc;
	entry->modifier = modifier;
}

static void dmabuf_format(void *data, struct zwp_linux_dmabuf_v1 *dmabuf,
			  uint32_t format)
{
	// For versions >= 3, use modifier events instead.
	if (zwp_linux_dmabuf_v1_get_version(dmabuf) >= 3)
		return;

	dmabuf_store_format(data, format, DRM_FORMAT_MOD_INVALID);
}

static void dmabuf_modifier(void *data, struct zwp_linux_dmabuf_v1 *dmabuf,
			  uint32_t format, uint32_t modifier_hi, uint32_t modifier_lo)
{
	(void)dmabuf;

	uint64_t modifier = ((uint64_t)modifier_hi << 32) | modifier_lo;

	dmabuf_store_format(data, format, modifier);
}

static const struct zwp_linux_dmabuf_v1_listener dmabuf_listener = {
	.format = dmabuf_format,
	.modifier = dmabuf_modifier,
};

static void shortcuts_inhibitor_active(
	void *data, struct zwp_keyboard_shortcuts_inhibitor_v1 *inhibitor)
{
	(void)data;
	(void)inhibitor;
}

static void shortcuts_inhibitor_inactive(
	void *data, struct zwp_keyboard_shortcuts_inhibitor_v1 *inhibitor)
{
	(void)data;
	(void)inhibitor;
}

static const struct zwp_keyboard_shortcuts_inhibitor_v1_listener
	shortcuts_inhibitor_listener = {
		.active = shortcuts_inhibitor_active,
		.inactive = shortcuts_inhibitor_inactive,
};

static void registry_global(void *data, struct wl_registry *registry,
			    uint32_t id, const char *interface,
			    uint32_t version)
{
	(void)version;
	struct interfaces *ifaces = (struct interfaces *)data;
	if (strcmp(interface, wl_compositor_interface.name) == 0) {
		ifaces->compositor = (struct wl_compositor *)wl_registry_bind(
		    registry, id, &wl_compositor_interface, 3);
	} else if (strcmp(interface, wl_subcompositor_interface.name) == 0) {
		ifaces->subcompositor =
		    (struct wl_subcompositor *)wl_registry_bind(
			registry, id, &wl_subcompositor_interface, 1);
	} else if (strcmp(interface, wl_shm_interface.name) == 0) {
		ifaces->shm = (struct wl_shm *)wl_registry_bind(
		    registry, id, &wl_shm_interface, 1);
	} else if (strcmp(interface, wl_seat_interface.name) == 0) {
		ifaces->seat = (struct wl_seat *)wl_registry_bind(
		    registry, id, &wl_seat_interface, 5);
		wl_seat_add_listener(ifaces->seat, &wl_seat_listener, ifaces->context);
	} else if (strcmp(interface, wl_output_interface.name) == 0) {
		struct wl_output *output = (struct wl_output *)wl_registry_bind(
		    registry, id, &wl_output_interface, 2);
		dwl_context_output_add(ifaces->context, output, id);
	} else if (strcmp(interface, "zaura_shell") == 0 && version >= 6) {
		ifaces->aura = (struct zaura_shell *)wl_registry_bind(
		    registry, id, &zaura_shell_interface, 6);
	} else if (strcmp(interface, "zwp_linux_dmabuf_v1") == 0) {
		// Most modern compositors support version 3.
		uint32_t dmabuf_version = version < 3 ? version : 3;
		ifaces->linux_dmabuf = (struct zwp_linux_dmabuf_v1 *)wl_registry_bind(
			registry, id, &zwp_linux_dmabuf_v1_interface, dmabuf_version);
		if (ifaces->linux_dmabuf)
			zwp_linux_dmabuf_v1_add_listener(ifaces->linux_dmabuf,
				&dmabuf_listener, ifaces->context);
	} else if (strcmp(interface, xdg_wm_base_interface.name) == 0) {
		ifaces->xdg_wm_base = (struct xdg_wm_base *)wl_registry_bind(
		    registry, id, &xdg_wm_base_interface, 1);
		xdg_wm_base_add_listener(ifaces->xdg_wm_base, &xdg_wm_base_listener,
			NULL);
	} else if (strcmp(interface, "wp_viewporter") == 0) {
		ifaces->viewporter = (struct wp_viewporter *)wl_registry_bind(
		    registry, id, &wp_viewporter_interface, 1);
	} else if (strcmp(interface, "wp_fractional_scale_manager_v1") == 0) {
		ifaces->fractional_scale_manager =
		    (struct wp_fractional_scale_manager_v1 *)wl_registry_bind(
			registry, id, &wp_fractional_scale_manager_v1_interface, 1);
	} else if (strcmp(interface, "wp_virtio_gpu_metadata_v1") == 0) {
		ifaces->virtio_gpu_metadata =
			(struct wp_virtio_gpu_metadata_v1 *)wl_registry_bind(
			registry, id, &wp_virtio_gpu_metadata_v1_interface, 1);
	} else if (strcmp(interface,
			  zwp_keyboard_shortcuts_inhibit_manager_v1_interface.name) == 0) {
		ifaces->keyboard_shortcuts_inhibit =
			(struct zwp_keyboard_shortcuts_inhibit_manager_v1 *)wl_registry_bind(
			    registry, id,
			    &zwp_keyboard_shortcuts_inhibit_manager_v1_interface, 1);
	}
}

static void global_remove(void *data, struct wl_registry *registry, uint32_t id)
{
	(void)registry;

	struct interfaces *ifaces = (struct interfaces *)data;
	// If the ID matches any output, this will remove it. Otherwise, this is
	// a no-op.
	dwl_context_output_remove_destroy(ifaces->context, id);

	if (ifaces->aura &&
	    wl_proxy_get_id((struct wl_proxy *)ifaces->aura) == id) {
		zaura_shell_destroy(ifaces->aura);
		ifaces->aura = NULL;
	}

	// TODO(zachr): deal with the removal of some of the required
	// interfaces.
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global, .global_remove = global_remove};

static void toplevel_configure(void *data,
			       struct xdg_toplevel *xdg_toplevel,
			       int32_t width, int32_t height,
			       struct wl_array *states)
{
	(void)xdg_toplevel;
	(void)states;
	struct dwl_surface *surface = (struct dwl_surface *)data;

	// width/height are logical and may be 0 when the compositor has no
	// preference. Applying them happens in the configure handler below,
	// after ack_configure.
	surface->pending_window_width = width;
	surface->pending_window_height = height;
	fprintf(stderr, "gpu display: configure window=%dx%d\n", width, height);
}

static void toplevel_close(void *data,
			   struct xdg_toplevel *xdg_toplevel)
{
	(void)xdg_toplevel;
	struct dwl_surface *surface = (struct dwl_surface *)data;
	surface->close_requested = true;
}

static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure, .close = toplevel_close};

static void xdg_surface_configure_handler(void *data,
					  struct xdg_surface *xdg_surface,
					  uint32_t serial)
{
	struct dwl_surface *surface = (struct dwl_surface *)data;

	surface->window_width = surface->pending_window_width;
	surface->window_height = surface->pending_window_height;
	xdg_surface_ack_configure(xdg_surface, serial);
	dwl_surface_apply_destination(surface);
	// The viewport destination is double-buffered, so apply it right away;
	// otherwise the new size waits for the next guest frame, which may never
	// come on an idle desktop. Damage the whole buffer as well: a destination
	// change (output hotplug, unmaximize, scale change) exposes or moves
	// pixels that the compositor has not been told to repaint, so the new
	// right/bottom area would stay stale until the next guest frame or a
	// pointer move.
	dwl_surface_damage_full(surface);
	wl_surface_commit(surface->wl_surface);
	wl_display_flush(surface->context->display);
}

static const struct xdg_surface_listener xdg_surface_listener = {
	.configure = xdg_surface_configure_handler
};

static void surface_enter(void *data, struct wl_surface *wl_surface,
			  struct wl_output *wl_output)
{
	struct dwl_surface *surface = (struct dwl_surface *)data;

	struct output *output =
	    (struct output *)wl_output_get_user_data(wl_output);

	if (!surface->has_preferred_scale) {
		surface->scale = (output->device_scale_factor / 1000.0) *
				 (output->current_scale / 1000.0);
	}

	if (surface->viewport) {
		if (surface->xdg_toplevel) {
			dwl_surface_apply_destination(surface);
		} else {
			wp_viewport_set_destination(
			    surface->viewport, ceil(surface->width / surface->scale),
			    ceil(surface->height / surface->scale));
		}
	} else {
		wl_surface_set_buffer_scale(wl_surface,
					    (int32_t)(surface->scale + 0.5));
	}

	/* The surface just entered an output; its destination may be new. */
	dwl_surface_damage_full(surface);
	wl_surface_commit(wl_surface);
}

static void surface_leave(void *data, struct wl_surface *wl_surface,
			  struct wl_output *output)
{
	(void)data;
	(void)wl_surface;
	(void)output;
}

static const struct wl_surface_listener surface_listener = {
    .enter = surface_enter, .leave = surface_leave};

static void error_callback_stub(const char *message) {
	(void)message;
}

struct dwl_context *dwl_context_new(dwl_error_callback_type error_callback)
{
	struct dwl_context *ctx = calloc(1, sizeof(struct dwl_context));
	if (!ctx)
		return NULL;
	wl_array_init(&ctx->dmabuf_formats);
	ctx->ifaces.context = ctx;
	ctx->error_callback = error_callback ? error_callback : error_callback_stub;
	return ctx;
}

void dwl_context_destroy(struct dwl_context **self)
{
	if ((*self)->display)
		wl_display_disconnect((*self)->display);
	wl_array_release(&(*self)->dmabuf_formats);
	free(*self);
	*self = NULL;
}

bool dwl_context_setup(struct dwl_context *self, const char *socket_path)
{
	struct wl_display *display = wl_display_connect(socket_path);
	if (!display) {
		self->error_callback("failed to connect to display");
		return false;
	}
	self->display = display;
	wl_display_set_user_data(display, self);

	struct wl_registry *registry = wl_display_get_registry(display);
	if (!registry) {
		self->error_callback("failed to get registry");
		goto fail;
	}

	struct interfaces *ifaces = &self->ifaces;
	wl_registry_add_listener(registry, &registry_listener, ifaces);

	if (wl_display_roundtrip(display) < 0)
		goto fail;

	dwl_context_output_get_aura(self);

	// Second roundtrip, so supported format-modifier pairs are populated.
	if (wl_display_roundtrip(display) < 0)
		goto fail;

	if (!ifaces->shm) {
		self->error_callback("missing interface shm");
		goto fail;
	}
	if (!ifaces->compositor) {
		self->error_callback("missing interface compositor");
		goto fail;
	}
	if (!ifaces->subcompositor) {
		self->error_callback("missing interface subcompositor");
		goto fail;
	}
	if (!ifaces->seat) {
		self->error_callback("missing interface seat");
		goto fail;
	}
	if (!ifaces->linux_dmabuf) {
		self->error_callback("missing interface linux_dmabuf");
		goto fail;
	}
	if (!ifaces->xdg_wm_base) {
		self->error_callback("missing interface xdg_wm_base");
		goto fail;
	}

	return true;

fail:
	wl_display_disconnect(display);
	self->display = NULL;
	return false;
}

int dwl_context_fd(struct dwl_context *self)
{
	return wl_display_get_fd(self->display);
}

void dwl_context_dispatch(struct dwl_context *self)
{
	wl_display_dispatch(self->display);
	if (self->output_added) {
		self->output_added = false;
		dwl_context_output_get_aura(self);
		wl_display_roundtrip(self->display);
	}
}

static void linux_buffer_created(
    void *data, struct zwp_linux_buffer_params_v1 *zwp_linux_buffer_params_v1,
    struct wl_buffer *buffer)
{
	(void)zwp_linux_buffer_params_v1;
	struct dwl_dmabuf *dmabuf = (struct dwl_dmabuf *)data;
	dmabuf->buffer = buffer;
}

static void linux_buffer_failed(
    void *data, struct zwp_linux_buffer_params_v1 *zwp_linux_buffer_params_v1)
{
	(void)data;
	(void)zwp_linux_buffer_params_v1;
}

static const struct zwp_linux_buffer_params_v1_listener linux_buffer_listener =
    {.created = linux_buffer_created, .failed = linux_buffer_failed};

static void dmabuf_buffer_release(void *data, struct wl_buffer *buffer)
{
	struct dwl_dmabuf *dmabuf = (struct dwl_dmabuf *)data;
	(void)buffer;

	dmabuf->in_use = false;
}

static const struct wl_buffer_listener dmabuf_buffer_listener = {
    .release = dmabuf_buffer_release};

static bool dwl_context_add_dmabuf(struct dwl_context *self,
				   struct dwl_dmabuf *dmabuf)
{
	size_t i;
	for (i = 0; i < MAX_BUFFER_COUNT; i++) {
		if (!self->dmabufs[i]) {
			self->dmabufs[i] = dmabuf;
			return true;
		}
	}

	return false;
}

static void dwl_context_remove_dmabuf(struct dwl_context *self,
				      uint32_t import_id)
{
	size_t i;
	for (i = 0; i < MAX_BUFFER_COUNT; i++) {
		if (self->dmabufs[i] &&
		    self->dmabufs[i]->import_id == import_id) {
			self->dmabufs[i] = NULL;
		}
	}
}

static struct dwl_dmabuf *dwl_context_get_dmabuf(struct dwl_context *self,
					         uint32_t import_id)
{
	size_t i;
	for (i = 0; i < MAX_BUFFER_COUNT; i++) {
		if (self->dmabufs[i] &&
		    self->dmabufs[i]->import_id == import_id) {
			return self->dmabufs[i];
		}
	}

	return NULL;
}

struct dwl_dmabuf *dwl_context_dmabuf_new(struct dwl_context *self,
					  uint32_t import_id,
					  int fd, uint32_t offset,
					  uint32_t stride, uint64_t modifier,
					  uint32_t width, uint32_t height,
					  uint32_t fourcc)
{
	struct dwl_dmabuf *dmabuf = calloc(1, sizeof(struct dwl_dmabuf));
	if (!dmabuf) {
		self->error_callback("failed to allocate dwl_dmabuf");
		return NULL;
	}
	dmabuf->width = width;
	dmabuf->height = height;

	struct zwp_linux_buffer_params_v1 *params =
	    zwp_linux_dmabuf_v1_create_params(self->ifaces.linux_dmabuf);
	if (!params) {
		self->error_callback("failed to allocate zwp_linux_buffer_params_v1");
		free(dmabuf);
		return NULL;
	}

	zwp_linux_buffer_params_v1_add_listener(params, &linux_buffer_listener,
						dmabuf);
	zwp_linux_buffer_params_v1_add(params, fd, 0 /* plane_idx */, offset,
				       stride, modifier >> 32,
				       (uint32_t)modifier);
	zwp_linux_buffer_params_v1_create(params, width, height, fourcc, 0);
	wl_display_roundtrip(self->display);
	zwp_linux_buffer_params_v1_destroy(params);

	if (!dmabuf->buffer) {
		self->error_callback("failed to get wl_buffer for dmabuf");
		free(dmabuf);
		return NULL;
	}

	wl_buffer_add_listener(dmabuf->buffer, &dmabuf_buffer_listener, dmabuf);

	dmabuf->import_id = import_id;
	dmabuf->context = self;
	if (!dwl_context_add_dmabuf(self, dmabuf)) {
		self->error_callback("failed to add dmabuf to context");
		free(dmabuf);
		return NULL;
	}

	return dmabuf;
}

void dwl_dmabuf_destroy(struct dwl_dmabuf **self)
{
	dwl_context_remove_dmabuf((*self)->context, (*self)->import_id);
	wl_buffer_destroy((*self)->buffer);
	free(*self);
	*self = NULL;
}

static void surface_buffer_release(void *data, struct wl_buffer *buffer)
{
	struct dwl_surface *surface = (struct dwl_surface *)data;
	(void)buffer;

	size_t i;
	for (i = 0; i < surface->buffer_count; i++) {
		if (buffer == surface->buffers[i]) {
			surface->buffer_use_bit_mask &= ~(1 << i);
			break;
		}
	}
}

static const struct wl_buffer_listener surface_buffer_listener = {
    .release = surface_buffer_release};

static struct dwl_surface *dwl_context_get_surface(struct dwl_context *self,
					           uint32_t surface_id)
{
	size_t i;
	for (i = 0; i < MAX_BUFFER_COUNT; i++) {
		if (self->surfaces[i] &&
		    self->surfaces[i]->surface_id == surface_id) {
			return self->surfaces[i];
		}
	}

	return NULL;
}

static bool dwl_context_add_surface(struct dwl_context *self,
				    struct dwl_surface *surface)
{
	size_t i;
	for (i = 0; i < MAX_BUFFER_COUNT; i++) {
		if (!self->surfaces[i]) {
			self->surfaces[i] = surface;
			return true;
		}
	}

	return false;
}

static void dwl_context_remove_surface(struct dwl_context *self,
				       uint32_t surface_id)
{
	size_t i;
	for (i = 0; i < MAX_BUFFER_COUNT; i++) {
		if (self->surfaces[i] &&
		    self->surfaces[i]->surface_id == surface_id) {
			self->surfaces[i] = NULL;
		}
	}
}

struct dwl_surface *dwl_context_surface_new(struct dwl_context *self,
					    uint32_t parent_id,
					    uint32_t  surface_id,
					    int shm_fd, size_t shm_size,
					    size_t buffer_size, uint32_t width,
					    uint32_t height, uint32_t stride,
					    uint32_t flags)
{
	if (buffer_size == 0)
		return NULL;

	size_t buffer_count = shm_size / buffer_size;
	if (buffer_count == 0)
		return NULL;
	if (buffer_count > MAX_BUFFER_COUNT)
		return NULL;

	struct dwl_surface *disp_surface =
	    calloc(1, sizeof(struct dwl_surface) +
			  sizeof(struct wl_buffer *) * buffer_count);
	if (!disp_surface)
		return NULL;

	disp_surface->context = self;
	disp_surface->width = width;
	disp_surface->height = height;
	disp_surface->scale = DEFAULT_SCALE;
	disp_surface->buffer_count = buffer_count;

	struct wl_shm_pool *shm_pool =
	    wl_shm_create_pool(self->ifaces.shm, shm_fd, shm_size);
	if (!shm_pool) {
		self->error_callback("failed to make shm pool");
		goto fail;
	}

	size_t i;
	uint32_t format = (flags & DWL_SURFACE_FLAG_HAS_ALPHA)?
		WL_SHM_FORMAT_ARGB8888:WL_SHM_FORMAT_XRGB8888;

	for (i = 0; i < buffer_count; i++) {
		struct wl_buffer *buffer = wl_shm_pool_create_buffer(
		    shm_pool, buffer_size * i, width, height, stride, format);
		if (!buffer) {
			self->error_callback("failed to create buffer");
			goto fail;
		}
		disp_surface->buffers[i] = buffer;
	}

	for (i = 0; i < buffer_count; i++)
		wl_buffer_add_listener(disp_surface->buffers[i],
				       &surface_buffer_listener, disp_surface);

	disp_surface->wl_surface =
	    wl_compositor_create_surface(self->ifaces.compositor);
	if (!disp_surface->wl_surface) {
		self->error_callback("failed to make surface");
		goto fail;
	}

	wl_surface_add_listener(disp_surface->wl_surface, &surface_listener,
				disp_surface);

	struct wl_region *region = wl_compositor_create_region(self->ifaces.compositor);
	if (!region) {
		self->error_callback("failed to make region");
		goto fail;
	}

	bool receive_input = (flags & DWL_SURFACE_FLAG_RECEIVE_INPUT);
	if (receive_input) {
		wl_region_add(region, 0, 0, width, height);
	} else {
		// We have to add an empty region because NULL doesn't work
		wl_region_add(region, 0, 0, 0, 0);
	}
	wl_surface_set_input_region(disp_surface->wl_surface, region);
	wl_surface_set_opaque_region(disp_surface->wl_surface, region);
	wl_region_destroy(region);

	if (!parent_id) {
		disp_surface->xdg_surface = xdg_wm_base_get_xdg_surface(
		    self->ifaces.xdg_wm_base, disp_surface->wl_surface);
		if (!disp_surface->xdg_surface) {
			self->error_callback("failed to make xdg shell surface");
			goto fail;
		}

		disp_surface->xdg_toplevel =
		    xdg_surface_get_toplevel(disp_surface->xdg_surface);
		if (!disp_surface->xdg_toplevel) {
			self->error_callback("failed to make toplevel xdg shell surface");
			goto fail;
		}
		xdg_toplevel_set_title(disp_surface->xdg_toplevel, "crosvm");
		xdg_toplevel_add_listener(disp_surface->xdg_toplevel,
					      &toplevel_listener, disp_surface);

		xdg_surface_add_listener(disp_surface->xdg_surface,
					     &xdg_surface_listener,
					     disp_surface);
		if (self->ifaces.aura) {
			disp_surface->aura = zaura_shell_get_aura_surface(
			    self->ifaces.aura, disp_surface->wl_surface);
			if (!disp_surface->aura) {
				self->error_callback("failed to make aura surface");
				goto fail;
			}
			zaura_surface_set_frame(
			    disp_surface->aura,
			    ZAURA_SURFACE_FRAME_TYPE_NORMAL);
		}

		// signal that the surface is ready to be configured
		if (self->ifaces.keyboard_shortcuts_inhibit) {
			disp_surface->shortcuts_inhibitor =
				zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(
					self->ifaces.keyboard_shortcuts_inhibit,
					disp_surface->wl_surface, self->ifaces.seat);
			if (!disp_surface->shortcuts_inhibitor) {
				self->error_callback("failed to inhibit keyboard shortcuts");
				goto fail;
			}
			zwp_keyboard_shortcuts_inhibitor_v1_add_listener(
				disp_surface->shortcuts_inhibitor,
				&shortcuts_inhibitor_listener, NULL);
		}

		wl_surface_commit(disp_surface->wl_surface);

		// wait for the surface to be configured
		wl_display_roundtrip(self->display);
	} else {
		struct dwl_surface *parent_surface =
			dwl_context_get_surface(self, parent_id);

		if (!parent_surface) {
			self->error_callback("failed to find parent_surface");
			goto fail;
		}

		disp_surface->subsurface = wl_subcompositor_get_subsurface(
		    self->ifaces.subcompositor, disp_surface->wl_surface,
		    parent_surface->wl_surface);
		if (!disp_surface->subsurface) {
			self->error_callback("failed to make subsurface");
			goto fail;
		}
		wl_subsurface_set_desync(disp_surface->subsurface);
		disp_surface->parent = parent_surface;
	}

	if (self->ifaces.viewporter) {
		disp_surface->viewport = wp_viewporter_get_viewport(
		    self->ifaces.viewporter, disp_surface->wl_surface);
		if (!disp_surface->viewport) {
			self->error_callback("failed to make surface viewport");
			goto fail;
		}
	}

	if (self->ifaces.fractional_scale_manager) {
		disp_surface->fractional_scale =
		    wp_fractional_scale_manager_v1_get_fractional_scale(
			self->ifaces.fractional_scale_manager,
			disp_surface->wl_surface);
		if (!disp_surface->fractional_scale) {
			self->error_callback(
			    "failed to make surface fractional scale");
			goto fail;
		}
		wp_fractional_scale_v1_add_listener(
		    disp_surface->fractional_scale, &fractional_scale_listener,
		    disp_surface);
	}

	if (self->ifaces.virtio_gpu_metadata) {
		disp_surface->virtio_gpu_surface_metadata =
			wp_virtio_gpu_metadata_v1_get_surface_metadata(
				self->ifaces.virtio_gpu_metadata, disp_surface->wl_surface);
		if (!disp_surface->virtio_gpu_surface_metadata) {
			self->error_callback("failed to make surface virtio surface metadata");
			goto fail;
		}
	}

	wl_surface_attach(disp_surface->wl_surface, disp_surface->buffers[0], 0,
			  0);
	dwl_surface_damage_full(disp_surface);
	wl_shm_pool_destroy(shm_pool);

	// Needed to get outputs before iterating them.
	wl_display_roundtrip(self->display);

	// Assuming that this surface will enter the internal output initially,
	// trigger a surface enter for that output before doing the first
	// surface commit. THis is to avoid unpleasant artifacts when the
	// surface first appears.
	struct output *output;
	outputs_for_each(self, i, output)
	{
		if (output->internal) {
			surface_enter(disp_surface, disp_surface->wl_surface,
				      output->output);
		}
	}

	wl_surface_commit(disp_surface->wl_surface);
	wl_display_flush(self->display);

	disp_surface->surface_id = surface_id;
	if (!dwl_context_add_surface(self, disp_surface)) {
		self->error_callback("failed to add surface to context");
		goto fail;
	}

	return disp_surface;
fail:
	if (disp_surface->shortcuts_inhibitor)
		zwp_keyboard_shortcuts_inhibitor_v1_destroy(
			disp_surface->shortcuts_inhibitor);
	if (disp_surface->fractional_scale)
		wp_fractional_scale_v1_destroy(disp_surface->fractional_scale);
	if (disp_surface->virtio_gpu_surface_metadata)
		wp_virtio_gpu_surface_metadata_v1_destroy(
			disp_surface->virtio_gpu_surface_metadata);
	if (disp_surface->viewport)
		wp_viewport_destroy(disp_surface->viewport);
	if (disp_surface->subsurface)
		wl_subsurface_destroy(disp_surface->subsurface);
	if (disp_surface->xdg_toplevel)
		xdg_toplevel_destroy(disp_surface->xdg_toplevel);
	if (disp_surface->xdg_surface)
		xdg_surface_destroy(disp_surface->xdg_surface);
	if (disp_surface->aura)
		zaura_surface_destroy(disp_surface->aura);
	if (disp_surface->wl_surface)
		wl_surface_destroy(disp_surface->wl_surface);
	for (i = 0; i < buffer_count; i++)
		if (disp_surface->buffers[i])
			wl_buffer_destroy(disp_surface->buffers[i]);
	if (shm_pool)
		wl_shm_pool_destroy(shm_pool);
	free(disp_surface);
	return NULL;
}

void dwl_surface_destroy(struct dwl_surface **self)
{
	size_t i;

	dwl_context_remove_surface((*self)->context, (*self)->surface_id);
	if ((*self)->shortcuts_inhibitor)
		zwp_keyboard_shortcuts_inhibitor_v1_destroy(
			(*self)->shortcuts_inhibitor);
	if ((*self)->fractional_scale)
		wp_fractional_scale_v1_destroy((*self)->fractional_scale);
	if ((*self)->virtio_gpu_surface_metadata)
		wp_virtio_gpu_surface_metadata_v1_destroy(
			(*self)->virtio_gpu_surface_metadata);
	if ((*self)->viewport)
		wp_viewport_destroy((*self)->viewport);
	if ((*self)->subsurface)
		wl_subsurface_destroy((*self)->subsurface);
	if ((*self)->xdg_toplevel)
		xdg_toplevel_destroy((*self)->xdg_toplevel);
	if ((*self)->xdg_surface)
		xdg_surface_destroy((*self)->xdg_surface);
	if ((*self)->aura)
		zaura_surface_destroy((*self)->aura);
	if ((*self)->wl_surface)
		wl_surface_destroy((*self)->wl_surface);
	for (i = 0; i < (*self)->buffer_count; i++)
		wl_buffer_destroy((*self)->buffers[i]);
	wl_display_flush((*self)->context->display);
	free(*self);
	*self = NULL;
}

void dwl_surface_commit(struct dwl_surface *self)
{
	// It is possible that we are committing frames faster than the
	// compositor can put them on the screen. This may result in dropped
	// frames, but this is acceptable considering there is no good way to
	// apply back pressure to the guest gpu driver right now. The intention
	// of this module is to help bootstrap gpu support, so it does not have
	// to have artifact free rendering.
	wl_surface_commit(self->wl_surface);
	wl_display_flush(self->context->display);
}

bool dwl_surface_buffer_in_use(struct dwl_surface *self, size_t buffer_index)
{
	return (self->buffer_use_bit_mask & (1 << buffer_index)) != 0;
}

void dwl_surface_flip(struct dwl_surface *self, size_t buffer_index)
{
	if (buffer_index >= self->buffer_count)
		return;
	dwl_surface_apply_destination(self);
	wl_surface_attach(self->wl_surface, self->buffers[buffer_index], 0, 0);
	dwl_surface_damage_full(self);
	dwl_surface_commit(self);
	self->buffer_use_bit_mask |= 1 << buffer_index;
}

void dwl_surface_flip_to(struct dwl_surface *self, uint32_t import_id)
{
	// Surface and dmabuf have to exist in same context.
	struct dwl_dmabuf *dmabuf = dwl_context_get_dmabuf(self->context,
							   import_id);
	if (!dmabuf)
		return;

	if (self->width != dmabuf->width || self->height != dmabuf->height)
		return;
	dwl_surface_apply_destination(self);
	wl_surface_attach(self->wl_surface, dmabuf->buffer, 0, 0);
	dwl_surface_damage_full(self);
	dwl_surface_commit(self);
	dmabuf->in_use = true;
}

bool dwl_surface_close_requested(const struct dwl_surface *self)
{
	return self->close_requested;
}

void dwl_surface_set_position(struct dwl_surface *self, uint32_t x, uint32_t y)
{
	if (self->subsurface) {
		// The guest cursor position is in the parent scanout's buffer
		// coordinates; the subsurface position is surface-local, so use
		// the parent's buffer-to-logical ratio rather than our own
		// output scale.
		double ratio = self->scale > 0 ? self->scale : 1.0;
		if (self->parent && self->parent->dest_width > 0)
			ratio = (double)self->parent->width /
				self->parent->dest_width;
		wl_subsurface_set_position(self->subsurface, x / ratio,
					   y / ratio);
		wl_surface_commit(self->wl_surface);
		wl_display_flush(self->context->display);
	}
}

const void* dwl_surface_descriptor(const struct dwl_surface *self)
{
	return self->wl_surface;
}

bool dwl_context_pending_events(const struct dwl_context *self)
{
	if (self->event_write_pos == self->event_read_pos)
		return false;

	return true;
}

void dwl_context_next_event(struct dwl_context *self, struct dwl_event *event)
{
	memcpy(event, self->event_cbuf + self->event_read_pos,
	       sizeof(struct dwl_event));

	if (++self->event_read_pos == EVENT_BUF_SIZE)
		self->event_read_pos = 0;
}

void dwl_surface_set_scanout_id(struct dwl_surface *self, uint32_t scanout_id)
{
	if (self->virtio_gpu_surface_metadata) {
		wp_virtio_gpu_surface_metadata_v1_set_scanout_id(
			self->virtio_gpu_surface_metadata, scanout_id);
	}
}
