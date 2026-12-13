/* SPDX-License-Identifier: MIT */
#include <linux/input-event-codes.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_text_input_v3.h>
#include "starry-system-v1-protocol.h"
#include "starry.h"

struct editor {
	struct starry_server *server;
	struct wlr_text_input_v3 *input;
	struct wl_listener enable, disable, commit, destroy;
};

void input_panel(struct starry_server *server) {
	if (server->system && wl_resource_get_version(server->system) >= 2) {
		starry_system_v1_send_keyboard(server->system,
			server->editor ? server->input_serial : 0, server->numeric);
	}
}

static void deactivate(struct starry_server *server) {
	if (server->editor) {
		server->editor = NULL;
		input_panel(server);
	}
}

static void activate(struct editor *ed) {
	struct starry_server *server = ed->server;
	struct wlr_text_input_v3 *input = ed->input;
	if (!input->focused_surface || !input->current_enabled ||
			input->focused_surface != server->seat->keyboard_state.focused_surface) return;
	/* zwp_text_input_v3 content purposes: digits, number, phone and PIN. */
	uint32_t purpose = input->current.content_type.purpose;
	bool numeric = purpose == 2 || purpose == 3 || purpose == 4 || purpose == 9;
	if (server->editor == input && server->numeric == numeric) return;
	server->editor = input;
	server->numeric = numeric;
	if (++server->input_serial == 0) ++server->input_serial;
	input_panel(server);
}

static void enabled(struct wl_listener *listener, void *data) {
	struct editor *ed = wl_container_of(listener, ed, enable);
	activate(ed);
}

static void committed(struct wl_listener *listener, void *data) {
	struct editor *ed = wl_container_of(listener, ed, commit);
	activate(ed);
}

static void disabled(struct wl_listener *listener, void *data) {
	struct editor *ed = wl_container_of(listener, ed, disable);
	if (ed->server->editor == ed->input) deactivate(ed->server);
}

static void destroyed(struct wl_listener *listener, void *data) {
	struct editor *ed = wl_container_of(listener, ed, destroy);
	disabled(&ed->disable, NULL);
	wl_list_remove(&ed->enable.link);
	wl_list_remove(&ed->disable.link);
	wl_list_remove(&ed->commit.link);
	wl_list_remove(&ed->destroy.link);
	free(ed);
}

static void focus(struct wlr_text_input_v3 *input, struct wlr_surface *surface) {
	if (input->focused_surface) wlr_text_input_v3_send_leave(input);
	if (surface && wl_resource_get_client(input->resource) == wl_resource_get_client(surface->resource))
		wlr_text_input_v3_send_enter(input, surface);
}

void input_focus(struct starry_server *server, struct wlr_surface *surface) {
	deactivate(server);
	struct wlr_text_input_v3 *input;
	wl_list_for_each(input, &server->inputs->text_inputs, link) focus(input, surface);
}

static void new_input(struct wl_listener *listener, void *data) {
	struct starry_server *server = wl_container_of(listener, server, new_text_input);
	struct wlr_text_input_v3 *input = data;
	struct editor *ed = calloc(1, sizeof(*ed));
	if (!ed) {
		wl_resource_post_no_memory(input->resource);
		return;
	}
	ed->server = server;
	ed->input = input;
	ed->enable.notify = enabled;
	ed->disable.notify = disabled;
	ed->commit.notify = committed;
	ed->destroy.notify = destroyed;
	wl_signal_add(&input->events.enable, &ed->enable);
	wl_signal_add(&input->events.disable, &ed->disable);
	wl_signal_add(&input->events.commit, &ed->commit);
	wl_signal_add(&input->events.destroy, &ed->destroy);
	focus(input, server->seat->keyboard_state.focused_surface);
}

void input_init(struct starry_server *server) {
	server->inputs = wlr_text_input_manager_v3_create(server->display);
	server->new_text_input.notify = new_input;
	wl_signal_add(&server->inputs->events.new_text_input, &server->new_text_input);
	wlr_seat_set_capabilities(server->seat, WL_SEAT_CAPABILITY_KEYBOARD);
}

static struct starry_server *focused_editor(struct wl_resource *resource, uint32_t serial) {
	struct starry_server *server = wl_resource_get_user_data(resource);
	struct wlr_text_input_v3 *input = server->editor;
	if (!input || !input->focused_surface || serial != server->input_serial ||
			input->focused_surface != server->seat->keyboard_state.focused_surface ||
			!server->screen_on || system_lock_mapped(server)) return NULL;
	return server;
}

static void keystroke(struct starry_server *server, uint32_t key) {
	uint32_t now = starry_now_msec();
	wlr_seat_keyboard_notify_key(server->seat, now, key, WL_KEYBOARD_KEY_STATE_PRESSED);
	wlr_seat_keyboard_notify_key(server->seat, now, key, WL_KEYBOARD_KEY_STATE_RELEASED);
}

void input_move_cursor(struct wl_client *client, struct wl_resource *resource,
		uint32_t serial, int32_t steps) {
	struct starry_server *server = focused_editor(resource, serial);
	if (!server || server->numeric || steps < -64 || steps > 64) return;
	for (int i = 0; i < abs(steps); ++i)
		keystroke(server, steps < 0 ? KEY_LEFT : KEY_RIGHT);
}

void input_key(struct wl_client *client, struct wl_resource *resource,
		uint32_t serial, const char *text) {
	struct starry_server *server = focused_editor(resource, serial);
	if (!server) return;
	if (!strcmp(text, "\b") || !strcmp(text, "\n")) {
		keystroke(server, *text == '\b' ? KEY_BACKSPACE : KEY_ENTER);
	} else {
		wlr_text_input_v3_send_commit_string(server->editor, text);
		wlr_text_input_v3_send_done(server->editor);
	}
}
