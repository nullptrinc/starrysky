/* SPDX-License-Identifier: MIT */
#include <dirent.h>
#include <math.h>
#include <dlfcn.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "canvas.h"
#include "constellation.h"
#include "starry-system-v1-client-protocol.h"
#include "starboard.h"

#define INDICATOR_WIDTH 134
#define INDICATOR_HEIGHT 5
#define TEXT_SIZE 13
#define CLOCK_SIZE 15
#define PILL_RADIUS 16
#define EDGE (STARRY_CAMERA_X - PILL_RADIUS)
#define GAP 10
#define BATTERY_HEIGHT 12

/* ---- plugin host ---- */

static bool host_add_status_item(struct starry_host *host, const struct starry_status_item *item) {
	struct starboard *sb = (struct starboard *)host;
	if (sb->status_item_count >= SB_MAX_STATUS_ITEMS || !item->text ||
			item->size < offsetof(struct starry_status_item, data) + sizeof(item->data)) {
		return false;
	}
	struct sb_status_item *slot = &sb->status_items[sb->status_item_count++];
	memset(slot, 0, sizeof(*slot));
	memcpy(&slot->item, item, item->size < sizeof(slot->item) ? item->size : sizeof(slot->item));
	return true;
}

static void host_refresh_status(struct starry_host *host) {
	struct starboard *sb = (struct starboard *)host;
	for (int i = 0; i < sb->status_item_count; i++) {
		sb->status_items[i].next_poll = 0;
	}
	status_update(sb);
}

static void host_log(struct starry_host *host, const char *format, ...) {
	va_list args;
	va_start(args, format);
	fprintf(stderr, "starboard plugin: ");
	vfprintf(stderr, format, args);
	fputc('\n', stderr);
	va_end(args);
}

static const struct starry_host_api host_api = {
	.size = sizeof(struct starry_host_api),
	.add_status_item = host_add_status_item,
	.refresh_status = host_refresh_status,
	.log = host_log,
};

static int plugin_filter(const struct dirent *entry) {
	size_t length = strlen(entry->d_name);
	return length > 3 && strcmp(entry->d_name + length - 3, ".so") == 0;
}

void status_load_plugins(struct starboard *sb, const char *directory) {
	struct dirent **entries;
	int count = scandir(directory, &entries, plugin_filter, alphasort);
	for (int i = 0; i < count; i++) {
		char path[512];
		snprintf(path, sizeof(path), "%s/%s", directory, entries[i]->d_name);
		free(entries[i]);
		void *handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
		const struct starry_plugin *plugin = handle ? dlsym(handle, "starry_plugin") : NULL;
		if (!plugin || plugin->abi != STARRY_PLUGIN_ABI || !plugin->init) {
			sb_log("Skipping plugin %s: %s", path, handle ? "no compatible starry_plugin" : dlerror());
			if (handle) {
				dlclose(handle);
			}
			continue;
		}
		if (!plugin->init((struct starry_host *)sb, &host_api)) {
			sb_log("Plugin %s failed to initialise", plugin->name);
			continue;
		}
		sb_log("Loaded plugin %s", plugin->name);
	}
	if (count > 0) {
		free(entries);
	}
}

/* ---- status bar and home indicator ---- */

static void blinks_changed(const struct cn_object *object, bool exists, void *data) {
	struct starboard *sb = data;
	if (strncmp(object->path, CN_NAMESPACE "apps/", strlen(CN_NAMESPACE "apps/")) == 0) {
		home_app_changed(sb, object, exists);
	} else if (strcmp(object->path, CN_NAMESPACE "appearance") == 0) {
		home_appearance_changed(sb, object, exists);
	} else if (strcmp(object->path, CN_NAMESPACE "audio/output") == 0) {
		if (exists) {
			sb->silent = cn_get_bool(object, "silent", false);
			uint32_t at = cn_get_int(object, "silentAtMs", 0);
			if (at != sb->silent_at) {
				sb->silent_at = at;
				sb->silent_notice = at && sb_now_msec() - at < 1500;
				if (sb->silent_notice) sb->charge_active = false;
			}
			volume_changed(sb, object);
		}
	} else {
		bool unplugged = sb->battery.present && !sb->battery.plugged;
		battery_changed(&sb->battery, object, exists);
		if (unplugged && sb->battery.present && sb->battery.plugged) {
			/* Same CLOCK_MONOTONIC deadline as the haptic service. */
			long due = cn_get_int(object, "plugAtMs", 0);
			sb->charge_start = due > 0 ? (uint32_t)due : sb_now_msec();
			sb->charge_active = true;
		}
	}
}

/* Subscribes to /blinks/power/ and the app registry, or again after
 * constellationd restarted. */
static void blinks_connect(struct starboard *sb) {
	if (sb->blinks && cn_fd(sb->blinks) < 0 && cn_reconnect(sb->blinks)) {
		sb_log("Constellation is back");
	}
	if (sb->blinks) {
		return;
	}
	sb->blinks = cn_connect();
	if (sb->blinks && (!cn_subscribe(sb->blinks, CN_NAMESPACE "power/") ||
			!cn_subscribe(sb->blinks, CN_NAMESPACE "apps/") ||
			!cn_subscribe(sb->blinks, CN_NAMESPACE "audio/output") ||
			!cn_subscribe(sb->blinks, CN_NAMESPACE "appearance"))) {
		cn_disconnect(sb->blinks);
		sb->blinks = NULL;
	}
}

int status_blinks_fd(struct starboard *sb) {
	return sb->blinks ? cn_fd(sb->blinks) : -1;
}

void status_blinks_dispatch(struct starboard *sb) {
	if (sb->blinks && !cn_dispatch(sb->blinks, blinks_changed, sb)) {
		sb_log("Constellation went away");
		sb->battery = (struct sb_battery_state){0};
	}
	status_update(sb);
}

static void status_tick(struct starboard *sb) {
	blinks_connect(sb);
	sb_timer_arm(&sb->status_tick, 1000);
	status_update(sb);
}

void status_create(struct starboard *sb) {
	sb->status = sb_surface_create(sb, true);
	sb->status_layer = starry_system_v1_get_layer_surface(sb->system, sb->status,
		STARRY_SYSTEM_V1_LAYER_OVERLAY);

	const int s = SB_SCALE;
	sb->indicator = sb_surface_create(sb, false);
	sb->indicator_layer = starry_system_v1_get_layer_surface(sb->system, sb->indicator,
		STARRY_SYSTEM_V1_LAYER_OVERLAY);
	starry_layer_surface_v1_set_position(sb->indicator_layer,
		(sb->width - INDICATOR_WIDTH) / 2, sb->height - 9);
	sb->indicator_canvas = canvas_create(sb->shm, INDICATOR_WIDTH * s, INDICATOR_HEIGHT * s);
	canvas_round_rect(sb->indicator_canvas, 0, 0, INDICATOR_WIDTH * s, INDICATOR_HEIGHT * s,
		2.5 * s, 0xe6ffffff);

	battery_load(STARRY_DATA_DIR "/icons/battery.svg", STARRY_DATA_DIR "/icons/battery.map");

	sb->status_tick.callback = status_tick;
	blinks_connect(sb);
	sb_timer_arm(&sb->status_tick, 1000);
	status_update(sb);
}

static void show_indicator(struct starboard *sb, bool shown) {
	if (sb->indicator_shown == shown) {
		return;
	}
	sb->indicator_shown = shown;
	wl_surface_attach(sb->indicator, shown ? sb->indicator_canvas->buffer : NULL, 0, 0);
	if (shown) {
		sb->indicator_canvas->busy = true;
		wl_surface_damage_buffer(sb->indicator, 0, 0, INT32_MAX, INT32_MAX);
	}
	wl_surface_commit(sb->indicator);
}

enum { CHARGE_FLIP_MS = 360, CHARGE_HOLD_MS = 1000 };

static void status_frame_done(void *data, struct wl_callback *callback, uint32_t time) {
	struct starboard *sb = data;
	wl_callback_destroy(callback);
	sb->status_frame = NULL;
	status_update(sb);
}

static const struct wl_callback_listener status_frame_listener = {
	.done = status_frame_done,
};

/* Play the same motion backwards on the way out. Sleep during the hold. */
static int charge_phase(struct starboard *sb, uint32_t now) {
	if (!sb->charge_active) {
		return 0;
	}
	int32_t elapsed = (int32_t)(now - sb->charge_start);
	if (!sb->battery.plugged || !sb->battery.present ||
			elapsed >= 2 * CHARGE_FLIP_MS + CHARGE_HOLD_MS) {
		sb->charge_active = false;
		return 0;
	}
	if (elapsed < 0) {
		return 0;
	}
	if (elapsed >= CHARGE_FLIP_MS && elapsed < CHARGE_FLIP_MS + CHARGE_HOLD_MS) {
		sb_timer_arm(&sb->status_tick, CHARGE_FLIP_MS + CHARGE_HOLD_MS - elapsed);
		return CHARGE_FLIP_MS;
	}
	return elapsed < CHARGE_FLIP_MS ? elapsed : 2 * CHARGE_FLIP_MS + CHARGE_HOLD_MS - elapsed;
}

/* Compress the face around its horizontal axis. Read outwards from the
 * centre so every source scanline is still intact when sampled. */
static void flip_face(struct canvas *canvas, int x, int width, double scale) {
	int half = 10 * SB_SCALE;
	for (int side = -1; side <= 1; side += 2) {
		int centre = canvas->height / 2 - (side < 0);
		for (int row = 0; row < half; row++) {
			uint32_t *dst = canvas->pixels + (centre + side * row) * canvas->width + x;
			if (row + 0.5 >= half * scale) {
				for (int i = 0; i < width; i++) {
					dst[i] = 0xff000000;
				}
			} else {
				int src = (int)((row + 0.5) / scale);
				if (src != row) {
					memcpy(dst, dst + side * (src - row) * canvas->width, width * sizeof(*dst));
				}
			}
		}
	}
}

/* Match the root backgrounds of the bundled Stardust windows. */
static uint32_t status_background(const struct sb_scene *scene) {
	if (!scene) {
		return 0; /* wallpaper */
	}
	const char *id = scene->app_id;
	if (!strcmp(id, "org.lunarmobile.haptics")) {
		return 0xff0d1017;
	}
	if (!strcmp(id, "org.lunarmobile.materials")) {
		return 0xff17191d;
	}
	if (!strcmp(id, "org.lunarmobile.phone") || !strcmp(id, "org.lunarmobile.battery")) {
		return 0xff0b0d17;
	}
	return 0xff090b12; /* Settings and default dark surface */
}

static bool is_wifi(const struct sb_status_item *item) {
	return item->item.id && !strcmp(item->item.id, "wifi");
}

enum { ISLAND_GROW_MS = 100, ISLAND_HOLD_MS = 300, ISLAND_RETURN_MS = 180 };

static double island_amount(struct starboard *sb, uint32_t now) {
	double elapsed = now - sb->island_start;
	if (sb->island_pressing) {
		double t = fmin(1, elapsed / ISLAND_GROW_MS);
		return 1 - (1 - sb->island_from) * (1 - t) * (1 - t);
	}
	double t = fmin(1, elapsed / ISLAND_RETURN_MS);
	return sb->island_from * (1 - t) * (1 - t) * (1 - t);
}

static bool island_contains(struct starboard *sb, struct sb_touch *point, double slop) {
	double end = sb->island_right - PILL_RADIUS;
	double cx = fmax(STARRY_CAMERA_X, fmin(point->x, end));
	return hypot(point->x - cx, point->y - STARRY_STATUS_HEIGHT / 2.0) <= PILL_RADIUS + slop;
}

static void island_return(struct starboard *sb, bool feedback) {
	uint32_t now = sb_now_msec();
	sb->island_from = island_amount(sb, now);
	sb->island_start = now;
	sb->island_pressing = false;
	sb_timer_arm(&sb->island_hold, 0);
	/* A new tap would interrupt the 510 ms charging score on the single motor. */
	if (feedback && (!sb->charge_active || (int32_t)(now - sb->charge_start) >= 510)) {
		sb_haptic("tap");
	}
	status_update(sb);
}

static void island_held(struct starboard *sb) {
	island_return(sb, true);
}

void status_touch_down(struct starboard *sb, struct sb_touch *point) {
	if (sb->island_touch || !island_contains(sb, point, 0)) {
		return;
	}
	uint32_t now = sb_now_msec();
	sb->island_touch = point;
	sb->island_from = island_amount(sb, now);
	sb->island_start = now;
	sb->island_pressing = true;
	sb->island_hold.callback = island_held;
	sb_timer_arm(&sb->island_hold, ISLAND_HOLD_MS);
	status_update(sb);
}

void status_touch_motion(struct starboard *sb, struct sb_touch *point) {
	if (point == sb->island_touch && sb->island_pressing && !island_contains(sb, point, 6)) {
		island_return(sb, false);
	}
}

void status_touch_up(struct starboard *sb, struct sb_touch *point, bool cancelled) {
	if (point != sb->island_touch) {
		return;
	}
	sb->island_touch = NULL;
	if (sb->island_pressing) {
		island_return(sb, !cancelled && sb_now_msec() - sb->island_start >= ISLAND_HOLD_MS);
	}
}

static void bell(struct canvas *c, double x, double y, double s, bool quiet, uint32_t color) {
	canvas_round_rect(c, x-s, y-7*s, 2*s, 3*s, s, color);
	canvas_round_rect(c, x-4.7*s, y-5.8*s, 9.4*s, 10*s, 4.7*s, color);
	canvas_round_rect(c, x-4.7*s, y-s, 9.4*s, 5*s, s, color);
	canvas_round_rect(c, x-6*s, y+2.6*s, 12*s, 2*s, s, color);
	canvas_round_rect(c, x-1.6*s, y+5.25*s, 3.2*s, 1.65*s, .8*s, color);
	if (quiet) {
		for (int pass = 0; pass < 2; pass++) {
			double r = (pass ? .85 : 1.8)*s;
			for (int i = -18; i <= 18; i++) {
				double d = i*s/3.;
				canvas_round_rect(c, x+d-r, y+d-r, r*2, r*2, r, pass ? color : 0xff000000);
			}
		}
	}
}

enum { NOTICE_FLIP = 240, NOTICE_HOLD = 1340, BELL_MS = 10000, RING_FADE = 320 };

/* Count from the return of the clock. Restored silent mode goes directly
 * to the ring without replaying the notification. */
static double ring_amount(struct starboard *sb, uint32_t now) {
	if (!sb->silent) return 0;
	if (!sb->silent_at) return 1;
	uint32_t age = now - sb->silent_at;
	const unsigned start = 2*NOTICE_FLIP + NOTICE_HOLD + BELL_MS;
	if (age < start) {
		uint32_t wait = start - age;
		if (wait < 1000) sb_timer_arm(&sb->status_tick, wait);
		return 0;
	}
	double t = fmin(1, (age-start+1.) / RING_FADE);
	return t*t*(3-2*t);
}

/* Courbet panel coordinates in physical pixels. Keep the 67 px cutout
 * and its guard band black. The two radii differ by exactly one pixel. */
static void camera_ring(struct canvas *c, double amount) {
	const double x = 99.5, y = 68;
	uint32_t alpha = lround(140 * amount);
	canvas_round_rect(c, x-36, y-36, 72, 72, 36, (alpha << 24) | 0xff393c);
	canvas_round_rect(c, x-35, y-35, 70, 70, 35, 0xff000000);
}

static int notice_phase(struct starboard *sb, uint32_t now) {
	int elapsed = now - sb->silent_at;
	const int flip = NOTICE_FLIP, hold = NOTICE_HOLD;
	sb->silent_return = elapsed >= flip + hold;
	if (elapsed >= 2*flip + hold) {
		sb->silent_notice = false;
		return 0;
	}
	if (elapsed >= flip && elapsed < flip + hold) {
		sb_timer_arm(&sb->status_tick, flip + hold - elapsed);
		return CHARGE_FLIP_MS;
	}
	return (elapsed < flip ? elapsed : 2*flip + hold - elapsed) * CHARGE_FLIP_MS / flip;
}

static void draw_status(struct starboard *sb, struct canvas *canvas, const char *clock,
		uint32_t background, int phase, double press) {
	const int s = SB_SCALE;
	const double cy = canvas->height / 2.0;
	const double radius = (PILL_RADIUS + 1.5 * press) * s;
	const double pill_left = STARRY_CAMERA_X * s - radius;
	const double clock_x = (STARRY_CAMERA_X + PILL_RADIUS + 2) * s;
	const double clock_end = clock_x + canvas_text_width(true, CLOCK_SIZE * s, clock);
	double t = (double)phase / CHARGE_FLIP_MS;
	double expansion = t * t * (3 - 2 * t);
	const char *notice = sb->silent ? "Без звука" : "Со звуком";
	double dim = sb->silent && (!sb->silent_notice || sb->silent_return) ? 1 - sb->silent_ring : 0;
	double normal = clock_end + (13 + 23*dim)*s;
	double expanded = sb->silent_notice ?
		clock_x + 34*s + canvas_text_width(true, 14*s, notice) : clock_end + 41*s;
	double pill_end = normal + (expanded-normal)*expansion + 8*press*s;
	sb->island_right = pill_end / s;
	/* Use the battery artwork's palette by level, even when charging. */
	uint32_t accent = sb->battery.level <= 20 ? 0xf10000 :
		sb->battery.level <= 50 ? 0xf1d100 : 0x43e900;

	if (background) {
		canvas_round_rect(canvas, 0, 0, canvas->width, canvas->height, 0, background);
	}
	/* Two physical pixels outside the pill, independent of logical scale. */
	if (phase > 0) {
		uint32_t outline = sb->silent_notice ? (sb->silent ? 0xff393c : 0xaaaab1) : accent;
		const double rim = 2;
		uint32_t alpha = lround(255 * expansion);
		canvas_round_rect(canvas, pill_left - rim, cy - radius - rim,
			pill_end - pill_left + 2 * rim, 2 * (radius + rim), radius + rim,
			(alpha << 24) | outline);
	}
	/* The left cap surrounds the real lens. Keep its centre fixed during presses. */
	canvas_round_rect(canvas, pill_left, cy - radius, pill_end - pill_left,
		2 * radius, radius, 0xff000000);
	if (sb->silent_ring > 0) camera_ring(canvas, sb->silent_ring);
	/* Let the capsule open before turning the face, leaving room for 100%. */
	double turn = sb->silent_notice ? fmax(0, (t - .55) / .45) : fmax(0, (t - .25) / .75);
	if (turn < 0.5) {
		/* Spread the digits while keeping the lens clear. */
		double x = clock_x + 2.5 * s * press;
		for (const char *c = clock; *c; c++) {
			char digit[] = { *c, 0 };
			canvas_text(canvas, true, CLOCK_SIZE * s, x, cy + 5 * s, 0xffffffff, digit);
			x += canvas_text_width(true, CLOCK_SIZE * s, digit) + 0.8 * s * press;
		}
		if (dim > 0) {
			uint32_t red = lround(151*dim), green = lround(67*dim), blue = lround(65*dim);
			bell(canvas, x + 14*s*dim, cy, .86*s*dim, true,
				0xff000000 | red << 16 | green << 8 | blue);
		}
	} else if (sb->silent_notice) {
		bell(canvas, clock_x + 8*s, cy, 1.08*s, sb->silent, sb->silent ? 0xffff716e : 0xff69e2ac);
		canvas_text(canvas, true, 14*s, clock_x + 21*s, cy + 5*s, 0xffffffff, notice);
	} else {
		char percent[12];
		snprintf(percent, sizeof(percent), "%d%%", sb->battery.level);
		double width = canvas_text_width(true, CLOCK_SIZE * s, percent);
		double x = (clock_x + pill_end - width - 25 * s) / 2;
		battery_draw_bolt(canvas, x + 5 * s, cy, 14 * s);
		canvas_text(canvas, true, CLOCK_SIZE * s, x + 15 * s, cy + 5 * s,
			0xff000000 | accent, percent);
	}
	if (turn > 0 && turn < 1) {
		flip_face(canvas, clock_x - s, pill_end - clock_x - 4 * s, fabs(cos(M_PI * turn)));
	}

	double left = pill_end + GAP * s;
	double right = canvas->width - EDGE * s;
	double battery_width = battery_draw(canvas, right, cy - BATTERY_HEIGHT * s / 2.0,
		BATTERY_HEIGHT * s, &sb->battery, true);
	if (battery_width > 0) {
		right -= battery_width + 6 * s;
	}
	for (int i = 0; i < sb->status_item_count; i++) {
		const struct sb_status_item *item = &sb->status_items[i];
		if (is_wifi(item) && item->text[0] && right - left >= 18 * s) {
			int level = item->text[0] - '0';
			canvas_wifi(canvas, right - 9 * s, cy, s, level >= 1 && level <= 4 ? level : 0);
			right -= (18 + 6) * s;
			break;
		}
	}
	/* No modem yet. Keep every cellular bar in its inactive state. */
	if (right - left >= 17 * s) {
		right -= 17 * s;
		for (int i = 0; i < 4; i++) {
			double height = (4 + 8.0 * i / 3) * s;
			canvas_round_rect(canvas, right + i * 4.5 * s, cy + 6 * s - height,
				3.5 * s, height, s, 0x66ffffff);
		}
		right -= GAP * s;
	}
	double baseline = cy + 4.5 * s;
	for (int i = 0; i < sb->status_item_count; i++) {
		struct sb_status_item *item = &sb->status_items[i];
		if (is_wifi(item) || !item->text[0]) {
			continue;
		}
		char label[sizeof(item->text) + sizeof("…")];
		size_t len = strlen(item->text);
		memcpy(label, item->text, len + 1);
		double width = canvas_text_width(true, TEXT_SIZE * s, label);
		while (width > right - left && len) {
			/* Remove a whole UTF-8 character before adding the ellipsis. */
			do {
				len--;
			} while (len && (label[len] & 0xc0) == 0x80);
			strcpy(label + len, "…");
			width = canvas_text_width(true, TEXT_SIZE * s, label);
		}
		if (!len) {
			continue;
		}
		if (item->item.side == STARRY_STATUS_LEFT) {
			canvas_text(canvas, true, TEXT_SIZE * s, left, baseline, 0xffffffff, label);
			left += width + GAP * s;
		} else {
			right -= width;
			canvas_text(canvas, true, TEXT_SIZE * s, right, baseline, 0xffffffff, label);
			right -= GAP * s;
		}
	}
}

/* Polls due items and redraws only when something visible changed. */
void status_update(struct starboard *sb) {
	if (!sb->status) {
		return;
	}
	uint32_t now = sb_now_msec();
	for (int i = 0; i < sb->status_item_count; i++) {
		struct sb_status_item *item = &sb->status_items[i];
		if (item->next_poll <= now) {
			item->text[0] = 0;
			item->item.text(item->item.data, item->text, sizeof(item->text));
			item->next_poll = item->item.refresh_msec > 0 ?
				now + item->item.refresh_msec : UINT32_MAX;
		}
	}
	uint32_t background = status_background(sb_foreground_scene(sb));
	show_indicator(sb, background != 0);

	time_t wall = time(NULL);
	struct tm local;
	localtime_r(&wall, &local);
	char clock[16];
	strftime(clock, sizeof(clock), "%H:%M", &local);
	const struct sb_battery_state battery = sb->battery;
	int phase = sb->silent_notice ? notice_phase(sb, now) : charge_phase(sb, now);
	sb->silent_ring = ring_amount(sb, now);
	double press = island_amount(sb, now);
	bool moving = (sb->silent_ring > 0 && sb->silent_ring < 1) ||
		((sb->silent_notice || sb->charge_active) && phase != CHARGE_FLIP_MS) ||
		(sb->island_pressing ? press < 1 : press > 0);
	char key[sizeof(sb->status_key)];
	int length = snprintf(key, sizeof(key), "%s|%x|%d|%d|%d|%d|%d|%d,%d,%d,%d,%d", clock, background, sb->silent, sb->silent_notice, (int)lround(sb->silent_ring*1000), phase, (int)lround(press * 1000),
		battery.present, battery.level, battery.charging, battery.saver, battery.plugged);
	for (int i = 0; i < sb->status_item_count && length < (int)sizeof(key); i++) {
		length += snprintf(key + length, sizeof(key) - length, "|%s", sb->status_items[i].text);
	}
	if (!moving && strcmp(key, sb->status_key) == 0) {
		return;
	}
	snprintf(sb->status_key, sizeof(sb->status_key), "%s", key);

	struct canvas *canvas = canvas_create(sb->shm, sb->width * SB_SCALE, STARRY_STATUS_HEIGHT * SB_SCALE);
	draw_status(sb, canvas, clock, background, phase, press);
	if (moving && !sb->status_frame) {
		sb->status_frame = wl_surface_frame(sb->status);
		wl_callback_add_listener(sb->status_frame, &status_frame_listener, sb);
	}
	wl_surface_attach(sb->status, canvas->buffer, 0, 0);
	canvas->busy = true;
	wl_surface_damage_buffer(sb->status, 0, 0, INT32_MAX, INT32_MAX);
	wl_surface_commit(sb->status);
	if (sb->status_canvas) {
		canvas_release(sb->status_canvas);
	}
	sb->status_canvas = canvas;
}
