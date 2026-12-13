/* SPDX-License-Identifier: MIT */
#include <math.h>
#include "canvas.h"
#include "constellation.h"
#include "starry-system-v1-client-protocol.h"
#include "starboard.h"

/* Courbet front render: panel y=[25,897), rocker y=[215,336).
 * Map the key to y=[174,285) on the 800-unit logical display. */
enum { WIDTH = 40, HEIGHT = 111, ROCKER_TOP = 174, EXTRA = 14, ENTER = 250, EXIT = 210,
	WIDE = 550, NARROW = 260, HOLD = 1200, PRESS = 240, STRETCH = 8 };

static double smooth(double t) {
	t = fmin(1, fmax(0, t));
	return t * t * (3 - 2*t);
}

/* Exact critically damped spring. Retargeting keeps velocity continuous. */
static void tension(struct starboard *sb, double target, double seconds) {
	double rate = target == 0 ? 14 : 16;
	double delta = sb->volume_offset - target;
	double v = sb->volume_speed + rate*delta;
	double decay = exp(-rate*seconds);
	sb->volume_offset = target + (delta + v*seconds)*decay;
	sb->volume_speed = (sb->volume_speed - rate*v*seconds)*decay;
}

/* The surface stays fixed. Move the entire capsule across the right clip
 * edge, including the first frame and any reversal during dismissal. */
static void draw_volume(struct starboard *sb, double wide) {
	const int s = SB_SCALE;
	struct canvas *c = canvas_create(sb->shm, WIDTH*s, (HEIGHT + EXTRA*2)*s);
	double top = (EXTRA - fmax(0, sb->volume_offset))*s;
	double bottom = (EXTRA + HEIGHT - fmin(0, sb->volume_offset))*s;
	double rest = (3 + 10*wide)*s;
	double strain = fmin(1, fabs(sb->volume_offset) / STRETCH);
	double radius = rest * (1 - .36*strain);
	/* Pull both sides inward without shifting the bar's centre. */
	double margin = (6 + 2*wide)*s + rest - radius;
	double cx = c->width + radius + 1 - (2*radius + margin + 1)*sb->volume_slide;
	double water = bottom - (bottom-top)*sb->volume_level/100.;
	int left = fmax(0, floor(cx-radius-2)), right = fmin(c->width, ceil(cx+radius+2));
	int first = fmax(0, floor(top-2)), end = fmin(c->height, ceil(bottom+2));
	for (int y = first; y < end; y++) {
		double dy = fmax(0, fmax(top + radius - y - .5, y + .5 - bottom + radius));
		double fill = fmin(1, fmax(0, y + 1 - water));
		for (int x = left; x < right; x++) {
			double d = hypot(x + .5 - cx, dy) - radius;
			double inner = fmin(1, fmax(0, .5 - d));
			double outer = fmin(1, fmax(0, 1.5 - d));
			unsigned a = lround((outer-inner)*96 + inner*(178 + 77*fill));
			unsigned gray = lround((outer-inner)*38 + inner*(25 + 230*fill));
			c->pixels[y*c->width+x] = (a << 24) | (gray * 0x010101);
		}
	}
	wl_surface_attach(sb->volume_surface, c->buffer, 0, 0);
	c->busy = true;
	wl_surface_damage_buffer(sb->volume_surface, 0, 0, INT32_MAX, INT32_MAX);
	wl_surface_commit(sb->volume_surface);
	canvas_release(c);
}

static void animate(struct starboard *sb) {
	uint32_t now = sb_now_msec();
	int remaining = (int32_t)(sb->volume_until - now);
	if (remaining <= 0) {
		wl_surface_attach(sb->volume_surface, NULL, 0, 0);
		wl_surface_commit(sb->volume_surface);
		sb->volume_visible = false;
		sb->volume_edge = 0;
		return;
	}
	double age = now - sb->volume_start;
	double dt = now - sb->volume_frame;
	sb->volume_frame = now;
	double wide = sb->volume_slide_from > 0 ? 0 : 1 - smooth((age - WIDE) / NARROW);
	double slide = sb->volume_slide_from + (1-sb->volume_slide_from)*smooth(age / ENTER);
	sb->volume_slide = slide * smooth(remaining / (double)EXIT);

	/* Track the changing repeat rate without imposing a second speed cap. */
	double diff = sb->volume_target - sb->volume_level;
	sb->volume_level += diff * (1 - exp(-dt / 32.));
	bool pressed = sb->volume_held || now - sb->volume_press < PRESS;
	double target = pressed ? sb->volume_edge * STRETCH : 0;
	tension(sb, target, dt / 1000.);
	draw_volume(sb, wide);
	bool moving = age < WIDE + NARROW || remaining <= EXIT ||
		fabs(diff) > .01 || fabs(sb->volume_offset-target) > .01 ||
		fabs(sb->volume_speed) > .1 || (sb->volume_edge && pressed && !sb->volume_held);
	sb_timer_arm(&sb->volume_timer, moving ? 16 : remaining - EXIT);
}

void volume_changed(struct starboard *sb, const struct cn_object *obj) {
	uint32_t at = cn_get_int(obj, "rockerAtMs", 0), now = sb_now_msec();
	if (!at || now - at > HOLD) return;
	bool held = cn_get_int(obj, "rockerHeld", 0) != 0;
	if (at == sb->volume_at) {
		if (sb->volume_visible && sb->volume_held && !held) {
			sb->volume_held = false;
			sb->volume_level = sb->volume_target;
			sb->volume_frame = now;
			sb->volume_until = now + HOLD + EXIT;
			sb_timer_arm(&sb->volume_timer, 1);
		}
		return;
	}
	sb->volume_at = at;
	if (!sb->volume_surface) {
		sb->volume_surface = sb_surface_create(sb, false);
		sb->volume_layer = starry_system_v1_get_layer_surface(sb->system, sb->volume_surface,
			STARRY_SYSTEM_V1_LAYER_OVERLAY);
		starry_layer_surface_v1_set_position(sb->volume_layer,
			sb->width - WIDTH, sb->height * ROCKER_TOP / 800 - EXTRA);
		sb->volume_timer.callback = animate;
	}
	double level = cn_get_bool(obj, "muted", false) ? 0 : cn_get_int(obj, "volume", 0);
	if (!sb->volume_visible) {
		sb->volume_start = sb->volume_frame = now;
		sb->volume_level = cn_get_int(obj, "rockerFrom", level);
		sb->volume_slide_from = 0;
		sb->volume_offset = sb->volume_speed = 0;
	} else if ((int32_t)(sb->volume_until - now) < EXIT) {
		sb->volume_start = now;
		sb->volume_slide_from = sb->volume_slide;
	}
	sb->volume_target = fmin(100, fmax(0, level));
	int edge = level >= 100 ? 1 : level <= 0 ? -1 : 0;
	if (edge != sb->volume_edge || !sb->volume_held) sb->volume_press = now;
	sb->volume_edge = edge;
	sb->volume_held = held;
	sb->volume_until = now + HOLD + EXIT;
	if (!sb->volume_visible) {
		sb->volume_visible = true;
		animate(sb);
	} else if ((int32_t)(sb->volume_timer.deadline - now) > 16) {
		sb->volume_frame = now;
		sb_timer_arm(&sb->volume_timer, 16);
	}
}
