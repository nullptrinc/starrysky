/* SPDX-License-Identifier: MIT */
#include <math.h>
#include <string.h>
#include "canvas.h"
#include "starboard.h"
#include "starry-system-v1-client-protocol.h"

enum action { LETTER, SHIFT, SYMBOLS, SPACE, ERASE, RETURN };
struct key {
	enum action action;
	char label[20];
	double x, y, width, height;
};

/* Use the same geometry for drawing and hit testing. The bottom 28 units
 * belong to the system gesture, even when the keyboard is visible. */
static int layout(struct starboard *sb, struct key keys[64]) {
	static const char *rows[][4] = {
		{"1234567890", "qwertyuiop", "asdfghjkl", "zxcvbnm"},
		{"1234567890", "QWERTYUIOP", "ASDFGHJKL", "ZXCVBNM"},
		{"1234567890ё", "йцукенгшщзхъ", "фывапролджэ", "ячсмитьбю"},
		{"1234567890Ё", "ЙЦУКЕНГШЩЗХЪ", "ФЫВАПРОЛДЖЭ", "ЯЧСМИТЬБЮ"},
		{"!@#$%^&*()", "-_=+[]{}|\\", ".,:;'\"<>/?", "~`€£¥№…"},
		{"123", "456", "789", "0"},
	};
	int page = sb->numeric ? 5 : sb->symbols ? 4 : 2 * sb->russian + sb->shift;
	double w = sb->width - 6, h = sb->numeric ? 56 : 46;
	int n = 0;
	for (int i = 0; i < 4; i++) {
		const char *p = rows[page][i];
		int first = n;
		if (i == 3)
			keys[n++] = sb->numeric ? (struct key){ ERASE, "←" } : (struct key){ SHIFT, "↑" };
		while (*p) {
			struct key *key = &keys[n++];
			int len = 0;
			do key->label[len++] = *p++;
			while ((*p & 0xc0) == 0x80);
		}
		if (i == 3) {
			if (!sb->numeric) keys[n++] = (struct key){ ERASE, "←" };
			else keys[n++] = (struct key){ RETURN, "Готово" };
		}
		double unit = w / (n - first);
		for (int j = first; j < n; j++) {
			keys[j].x = 3 + unit * (j - first);
			keys[j].y = 5 + i * h;
			keys[j].width = unit;
			keys[j].height = h;
		}
	}
	if (!sb->numeric) {
		const char *labels[] = {sb->symbols ? "ABC" : "#+=",
			sb->russian ? "Пробел" : "Space", "Готово"};
		const enum action actions[] = {SYMBOLS, SPACE, RETURN};
		const double edges[] = {0, .22, .78, 1};
		for (int i = 0; i < 3; i++) {
			struct key *key = &keys[n++];
			*key = (struct key){ .action = actions[i], .x = 3 + edges[i] * w, .y = 5 + 4*h,
				.width = (edges[i+1] - edges[i]) * w, .height = h };
			strcpy(key->label, labels[i]);
		}
	}
	return n;
}

static int hit(struct key *keys, int count, double x, double y) {
	for (int i = 0; i < count; i++) {
		struct key *k = &keys[i];
		if (x >= k->x && x < k->x + k->width && y >= k->y && y < k->y + k->height)
			return i;
	}
	return -1;
}

/* The language control lives on its own system surface below the keys.
 * The last 28 units remain available to the compositor for swipe gestures. */
enum { CONTROL_HEIGHT = 44, FOOTER_HEIGHT = CONTROL_HEIGHT + 28, LANGUAGE_WIDTH = 82 };

static void present(struct wl_surface *surface, struct canvas *c) {
	wl_surface_attach(surface, c ? c->buffer : NULL, 0, 0);
	if (c) {
		c->busy = true;
		wl_surface_damage_buffer(surface, 0, 0, INT32_MAX, INT32_MAX);
	}
	wl_surface_commit(surface);
	if (c) canvas_release(c);
}

static void draw_footer(struct starboard *sb) {
	if (!sb->input_serial || sb->numeric) {
		present(sb->footer, NULL);
		return;
	}
	const int s = SB_SCALE;
	struct canvas *c = canvas_create(sb->shm, sb->width*s, FOOTER_HEIGHT*s);
	/* Transparent so the keyboard gradient continues behind the control. */
	const uint32_t color = sb->language_touch ? 0xff000000 | sb->accent : 0xffe1e6f0;
	/* Globe with a meridian and equator, independent of font coverage. */
	double cx = 27*s, cy = CONTROL_HEIGHT*s/2, r = 10*s;
	for (int i = 0; i < 180; i++) {
		double a = i * 2 * M_PI / 180;
		double x = r*cos(a), y = r*sin(a);
		canvas_round_rect(c, cx+x-2, cy+y-2, 4, 4, 2, color);
		canvas_round_rect(c, cx+x*.43-2, cy+y-2, 4, 4, 2, color);
	}
	canvas_round_rect(c, cx-r, cy-2, 2*r, 4, 2, color);
	present(sb->footer, c);
}

static void draw(struct starboard *sb) {
	if (!sb->keyboard) return;
	draw_footer(sb);
	if (!sb->input_serial) {
		present(sb->keyboard, NULL);
		return;
	}
	int height = sb->numeric ? 4*56 + 35 : 5*46 + 10 + FOOTER_HEIGHT;
	starry_layer_surface_v1_set_position(sb->keyboard_layer, 0, sb->height - height);
	const int s = SB_SCALE;
	struct canvas *c = canvas_create(sb->shm, sb->width*s, height*s);
	canvas_vertical_gradient(c, 0xff222735, 0xff11141d);
	struct key keys[64] = {0};
	int n = layout(sb, keys);
	for (int i = 0; i < n; i++) {
		struct key k = keys[i];
		bool lit = k.action == RETURN || (k.action == SHIFT && sb->shift);
		bool plain = k.action == LETTER || k.action == SPACE;
		uint32_t fill = lit ? 0xff000000 | sb->accent : plain ? 0xff424a5d : 0xff2e3546;
		if (sb->trackpad) fill = 0xff303646;
		canvas_round_rect(c, (k.x+2)*s, (k.y+3)*s, (k.width-4)*s, (k.height-6)*s, 7*s, fill);
		if (sb->trackpad) {
			if (k.action != SPACE) continue;
			strcpy(k.label, "←    |    →");
		}
		double size = (k.action == LETTER || k.action == SHIFT || k.action == ERASE ? 20 : 14)*s;
		double width = canvas_text_width(false, size, k.label);
		canvas_text(c, false, size, (k.x+k.width/2)*s-width/2, (k.y+k.height/2)*s+size*.34,
			lit ? 0xff101420 : 0xfffafbff, k.label);
	}
	present(sb->keyboard, c);
}

void keyboard_create(struct starboard *sb) {
	sb->keyboard = sb_surface_create(sb, true);
	sb->keyboard_layer = starry_system_v1_get_layer_surface(sb->system, sb->keyboard,
		STARRY_SYSTEM_V1_LAYER_OVERLAY);
	sb_sprite_init(sb, sb->keyboard, &sb->highlight, NULL);
	sb->footer = sb_surface_create(sb, true);
	sb->footer_layer = starry_system_v1_get_layer_surface(sb->system, sb->footer,
		STARRY_SYSTEM_V1_LAYER_OVERLAY);
	starry_layer_surface_v1_set_position(sb->footer_layer, 0, sb->height - FOOTER_HEIGHT);
	if (sb->input_serial) draw(sb);
}

void keyboard_show(void *data, struct starry_system_v1 *system, uint32_t serial, uint32_t numeric) {
	struct starboard *sb = data;
	sb_timer_arm(&sb->space_hold, 0);
	sb->trackpad = false;
	sb->input_serial = serial;
	sb->numeric = numeric;
	sb->shift = sb->symbols = false;
	sb->key_touch = sb->language_touch = NULL;
	if (sb->keyboard) sb_sprite_show(&sb->highlight, NULL);
	draw(sb);
}

static bool over_language(struct sb_touch *point) {
	return point->x >= 0 && point->x < LANGUAGE_WIDTH &&
		point->y >= 0 && point->y < CONTROL_HEIGHT;
}

void language_down(struct starboard *sb, struct sb_touch *point) {
	if (!sb->input_serial || sb->numeric || sb->key_touch || sb->language_touch ||
			!over_language(point)) return;
	sb->language_touch = point;
	draw_footer(sb);
}

void language_up(struct starboard *sb, struct sb_touch *point, bool cancel) {
	if (point != sb->language_touch) return;
	sb->language_touch = NULL;
	if (cancel || !over_language(point)) {
		draw_footer(sb);
		return;
	}
	sb->russian = !sb->russian;
	sb->shift = sb->symbols = false;
	draw(sb);
}

static void space_timeout(struct starboard *sb) {
	struct sb_touch *point = sb->key_touch;
	if (!point || !sb->input_serial) return;
	if (sb->trackpad) {
		/* Keep moving through long fields while held at the screen edge. */
		int direction = point->x < 14 ? -1 : point->x > sb->width - 14 ? 1 : 0;
		if (direction) {
			starry_system_v1_move_cursor(sb->system, sb->input_serial, direction);
			sb_timer_arm(&sb->space_hold, 90);
		}
		return;
	}
	sb->trackpad = true;
	sb->cursor_x = point->x;
	sb_sprite_show(&sb->highlight, NULL);
	sb_haptic("tap");
	draw(sb);
}

void keyboard_motion(struct starboard *sb, struct sb_touch *point) {
	if (point != sb->key_touch) return;
	if (!sb->trackpad) {
		if (hypot(point->x - point->start_x, point->y - point->start_y) > 14)
			sb_timer_arm(&sb->space_hold, 0);
		return;
	}
	const double step = 9;
	int steps = (point->x - sb->cursor_x) / step;
	if (steps) {
		sb->cursor_x += steps * step;
		starry_system_v1_move_cursor(sb->system, sb->input_serial, steps);
	}
	if (point->x >= 14 && point->x <= sb->width - 14)
		sb_timer_arm(&sb->space_hold, 0);
	else if (!sb->space_hold.deadline)
		sb_timer_arm(&sb->space_hold, 300);
}

void keyboard_down(struct starboard *sb, struct sb_touch *point) {
	if (!sb->input_serial || sb->key_touch || sb->language_touch) return;
	struct key keys[64] = {0};
	int n = layout(sb, keys);
	int i = hit(keys, n, point->x, point->y);
	if (i < 0) return;
	sb->key_touch = point;
	if (keys[i].action == SPACE && starry_system_v1_get_version(sb->system) >= 3) {
		sb->space_hold.callback = space_timeout;
		sb_timer_arm(&sb->space_hold, 350);
	}
	/* Update just one small subsurface on ordinary key presses. */
	struct key k = keys[i];
	struct canvas *c = canvas_create(sb->shm, (int)(k.width + .5) * SB_SCALE, (int)k.height * SB_SCALE);
	canvas_round_rect(c, 2*SB_SCALE, 3*SB_SCALE, c->width-4*SB_SCALE, c->height-6*SB_SCALE,
		7*SB_SCALE, 0x55ffffff);
	sb_sprite_move(&sb->highlight, k.x, k.y);
	sb_sprite_show(&sb->highlight, c);
	canvas_release(c);
	wl_surface_commit(sb->keyboard);
}

void keyboard_up(struct starboard *sb, struct sb_touch *point, bool cancel) {
	if (point != sb->key_touch) return;
	sb->key_touch = NULL;
	sb_timer_arm(&sb->space_hold, 0);
	if (sb->trackpad) {
		sb->trackpad = false;
		draw(sb);
		return;
	}
	sb_sprite_show(&sb->highlight, NULL);
	bool shift = sb->shift, symbols = sb->symbols;
	struct key keys[64] = {0};
	int n = layout(sb, keys);
	int i = hit(keys, n, point->start_x, point->start_y);
	if (!cancel && i >= 0 && i == hit(keys, n, point->x, point->y)) {
		struct key k = keys[i];
		static const char *const cues[] = {
			[LETTER] = "tap", [SHIFT] = "shift", [SYMBOLS] = "tap",
			[SPACE] = "space", [ERASE] = "erase", [RETURN] = "done",
		};
		sb_haptic(cues[k.action]);
		const char *text = NULL;
		switch (k.action) {
		case SHIFT: sb->symbols = false; sb->shift = !sb->shift; break;
		case SYMBOLS: sb->symbols = !sb->symbols; sb->shift = false; break;
		case SPACE: text = " "; break;
		case ERASE: text = "\b"; break;
		case RETURN: text = "\n"; break;
		case LETTER: text = k.label; sb->shift = false; break;
		}
		if (text) starry_system_v1_key(sb->system, sb->input_serial, text);
	}
	if (shift != sb->shift || symbols != sb->symbols)
		draw(sb);
	else
		wl_surface_commit(sb->keyboard);
}
