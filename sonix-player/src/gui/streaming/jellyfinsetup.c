#include "jellyfinsetup.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lvgl/lvgl.h"

#include "src/gui/fonts/fonts.h"
#include "src/gui/shell/confirm.h"
#include "src/gui/shell/gui.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/keyboard.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/system/core/lang.h"
#include "src/system/streaming/jellyfin.h"

// Jellyfin's own settings: where the server is, signing in, which library,
// quality. Everything that talks to the server runs on a short-lived thread
// and comes back through gui_post(); the page never waits.

lv_obj_t *jellyfinsetup_screen;

static gui_config_t *g_cfg;
static void (*on_changed)(void);

static lv_obj_t *server_value;
static lv_obj_t *tailnet_value;
static lv_obj_t *qc_row;
static lv_obj_t *password_row;
static lv_obj_t *library_row;
static lv_obj_t *library_value;
static lv_obj_t *signout_row;
static lv_obj_t *signout_value;
static lv_obj_t *quality_pills[5];
static const int QUALITY[5] = {0, 320, 256, 192, 128};
static const char *const QUALITY_NAME[5] = {"msrv_quality_original", "msrv_quality_320", "msrv_quality_256",
											"msrv_quality_192", "msrv_quality_128"};

static void refresh(void);

// ---------------------------------------------------------------------------
// Running things off the interface thread
// ---------------------------------------------------------------------------

typedef struct {
	bool (*work)(void *arg);
	void (*done)(bool ok, void *arg);
	void *arg;
	bool ok;
} task_t;

static void task_done_async(void *user) {
	task_t *t = user;
	toast_busy_end();
	t->done(t->ok, t->arg);
	free(t);
}

static void *task_main(void *user) {
	task_t *t = user;
	t->ok = t->work(t->arg);
	gui_post(task_done_async, t);
	return NULL;
}

static void run_task(const char *busy_key, bool (*work)(void *), void (*done)(bool, void *), void *arg) {
	task_t *t = calloc(1, sizeof(*t));
	if (!t) {
		return;
	}
	t->work = work;
	t->done = done;
	t->arg = arg;
	if (busy_key) {
		toast_busy(busy_key);
	}
	pthread_t th;
	if (pthread_create(&th, NULL, task_main, t) != 0) {
		toast_busy_end();
		free(t);
		return;
	}
	pthread_detach(th);
}

static void show_error(void) {
	const char *e = jellyfin_ops.last_error();
	toast_error(e ? e : "msrv_server_error");
}

// ---------------------------------------------------------------------------
// A text entry screen: one field and the keyboard
// ---------------------------------------------------------------------------

static lv_obj_t *entry_screen;
static lv_obj_t *entry_title;
static lv_obj_t *entry_field;
static lv_obj_t *entry_note;
static keyboard_t *entry_keyboard;
static void (*entry_accept)(const char *text);

static void entry_accept_cb(lv_event_t *e) {
	(void)e;
	char text[200];
	snprintf(text, sizeof(text), "%s", lv_textarea_get_text(entry_field));
	switch_screen(jellyfinsetup_screen);
	if (entry_accept) {
		entry_accept(text);
	}
}

static void build_entry_screen(gui_config_t *cfg) {
	entry_screen = lv_obj_create(NULL);
	lv_obj_add_style(entry_screen, &theme_style_screen, 0);
	entry_title = settingsrow_title(entry_screen, cfg, "jellyfin_server");
	int top = settingsrow_content_top(cfg);

	entry_field = lv_textarea_create(entry_screen);
	lv_textarea_set_one_line(entry_field, true);
	lv_obj_set_size(entry_field, cfg->screen_width - 2 * cfg->padding, 62);
	lv_obj_set_scrollbar_mode(entry_field, LV_SCROLLBAR_MODE_OFF);
	lv_obj_align(entry_field, LV_ALIGN_TOP_LEFT, cfg->padding, top);
	lv_obj_add_style(entry_field, &theme_style_card, 0);
	lv_obj_set_style_radius(entry_field, 12, 0);
	lv_obj_set_style_border_width(entry_field, 0, 0);
	lv_obj_set_style_shadow_width(entry_field, 0, 0);
	lv_obj_set_style_pad_all(entry_field, 14, 0);
	lv_obj_set_style_text_font(entry_field, &font_ui_24, 0);
	keyboard_style_caret(entry_field);

	entry_note = lv_label_create(entry_screen);
	lv_label_set_long_mode(entry_note, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(entry_note, cfg->screen_width - 2 * cfg->padding);
	lv_obj_align(entry_note, LV_ALIGN_TOP_LEFT, cfg->padding, top + 78);
	lv_obj_add_style(entry_note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(entry_note, &font_ui_18, 0);

	entry_keyboard = keyboard_create(entry_screen, cfg->screen_width, 316, entry_field, NULL, "ok", entry_accept_cb, NULL);
	switcher_attach_back_gesture(entry_screen);
}

static void open_entry(const char *title_key, const char *note_key, const char *text, void (*accept)(const char *)) {
	lv_label_set_text(entry_title, tr(title_key));
	lv_label_set_text(entry_note, tr(note_key));
	lv_textarea_set_password_mode(entry_field, false);
	lv_textarea_set_text(entry_field, text ? text : "");
	keyboard_reset(entry_keyboard);
	keyboard_set_field(entry_keyboard, entry_field);
	keyboard_show_caret(entry_field, true);
	entry_accept = accept;
	switch_screen(entry_screen);
}

// ---------------------------------------------------------------------------
// The server's addresses
// ---------------------------------------------------------------------------

static char probed_name[96];

static bool probe_work(void *arg) {
	(void)arg;
	return jellyfin_probe(probed_name, sizeof(probed_name));
}

static void probe_done(bool ok, void *arg) {
	(void)arg;
	if (ok) {
		char text[160];
		snprintf(text, sizeof(text), tr("jellyfin_found_server"), probed_name);
		toast_plain(text);
	} else {
		show_error();
	}
	refresh();
}

static void server_accepted(const char *text) {
	jellyfin_set_server(text);
	refresh();
	if (on_changed) {
		on_changed();
	}
	if (text[0]) {
		run_task("jellyfin_checking_server", probe_work, probe_done, NULL);
	}
}

static void tailnet_accepted(const char *text) {
	jellyfin_set_tailnet(text);
	refresh();
}

static void server_row_cb(lv_event_t *e) {
	(void)e;
	jellyfin_info_t info;
	jellyfin_info(&info);
	open_entry("jellyfin_server", "jellyfin_server_note", info.server, server_accepted);
}

static void tailnet_row_cb(lv_event_t *e) {
	(void)e;
	jellyfin_info_t info;
	jellyfin_info(&info);
	open_entry("jellyfin_away_address", "jellyfin_away_note", info.tailnet, tailnet_accepted);
}

// ---------------------------------------------------------------------------
// Library
// ---------------------------------------------------------------------------

static lv_obj_t *library_screen;
static lv_obj_t *library_list;
static jellyfin_library_t libraries[JELLYFIN_MAX_LIBRARIES];
static int library_count;

static bool libraries_work(void *arg) {
	(void)arg;
	library_count = jellyfin_libraries(libraries, JELLYFIN_MAX_LIBRARIES);
	return library_count >= 0;
}

static void library_pick_cb(lv_event_t *e) {
	int i = (int)(intptr_t)lv_event_get_user_data(e);
	if (i < 0 || i >= library_count) {
		return;
	}
	jellyfin_set_library(libraries[i].id, libraries[i].name);
	refresh();
	switch_screen(jellyfinsetup_screen);
	if (on_changed) {
		on_changed();
	}
}

static void libraries_done(bool ok, void *arg) {
	(void)arg;
	if (!ok) {
		show_error();
		return;
	}
	if (library_count == 0) {
		toast_error("jellyfin_no_music_library");
		return;
	}
	// One library: nothing to ask.
	if (library_count == 1) {
		jellyfin_set_library(libraries[0].id, libraries[0].name);
		refresh();
		if (on_changed) {
			on_changed();
		}
		return;
	}
	lv_obj_clean(library_list);
	for (int i = 0; i < library_count; i++) {
		lv_obj_t *value = NULL;
		lv_obj_t *row = settingsrow_add(library_list, "jellyfin_all_music", &value, library_pick_cb, (void *)(intptr_t)i);
		if (libraries[i].name[0]) {
			lv_label_set_text(settingsrow_name_label(row), libraries[i].name);
		}
	}
	switch_screen(library_screen);
}

static void choose_library(void) { run_task("loading", libraries_work, libraries_done, NULL); }

static void library_row_cb(lv_event_t *e) {
	(void)e;
	choose_library();
}

static void build_library_screen(gui_config_t *cfg) {
	library_screen = lv_obj_create(NULL);
	library_list = settingsrow_page(library_screen, cfg, "jellyfin_library");
	switcher_attach_back_gesture(library_screen);
}

// ---------------------------------------------------------------------------
// Signing in
// ---------------------------------------------------------------------------

static void signed_in(void) {
	toast_success("signed_in");
	refresh();
	switch_screen(jellyfinsetup_screen);
	choose_library();
}

// Quick Connect: a code on screen, approved from any signed-in Jellyfin app.

#define QC_POLL_MS 3000
#define QC_GIVE_UP_POLLS 100 // five minutes

static lv_obj_t *qc_screen;
static lv_obj_t *qc_code;
static lv_timer_t *qc_timer;
static bool qc_polling;
static int qc_polls;
static char qc_text[16];
static bool qc_failed;

static bool qc_begin_work(void *arg) {
	(void)arg;
	return jellyfin_qc_begin(qc_text, sizeof(qc_text));
}

static bool qc_poll_work(void *arg) {
	(void)arg;
	return jellyfin_qc_poll(&qc_failed);
}

static void qc_poll_done(bool ok, void *arg) {
	(void)arg;
	qc_polling = false;
	if (ok) {
		lv_timer_pause(qc_timer);
		signed_in();
	} else if (qc_failed) {
		lv_timer_pause(qc_timer);
		show_error();
		switch_screen(jellyfinsetup_screen);
	}
}

static void qc_timer_cb(lv_timer_t *t) {
	(void)t;
	if (lv_screen_active() != qc_screen) {
		lv_timer_pause(qc_timer);
		return;
	}
	if (qc_polling) {
		return;
	}
	if (++qc_polls > QC_GIVE_UP_POLLS) {
		lv_timer_pause(qc_timer);
		toast_error("jellyfin_qc_expired");
		switch_screen(jellyfinsetup_screen);
		return;
	}
	qc_polling = true;
	run_task(NULL, qc_poll_work, qc_poll_done, NULL);
}

static void qc_begin_done(bool ok, void *arg) {
	(void)arg;
	if (!ok) {
		show_error();
		return;
	}
	lv_label_set_text(qc_code, qc_text);
	qc_polls = 0;
	qc_polling = false;
	switch_screen(qc_screen);
	lv_timer_resume(qc_timer);
}

static void qc_row_cb(lv_event_t *e) {
	(void)e;
	run_task("jellyfin_checking_server", qc_begin_work, qc_begin_done, NULL);
}

static void build_qc_screen(gui_config_t *cfg) {
	qc_screen = lv_obj_create(NULL);
	lv_obj_t *c = settingsrow_page(qc_screen, cfg, "jellyfin_quick_connect");

	lv_obj_t *note = lv_label_create(c);
	lv_obj_set_width(note, lv_pct(100));
	lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
	lv_obj_add_style(note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(note, &font_ui_20, 0);
	lv_obj_set_style_text_align(note, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_pad_top(note, 20, 0);
	lv_label_set_text(note, tr("jellyfin_qc_note"));

	qc_code = lv_label_create(c);
	lv_obj_set_width(qc_code, lv_pct(100));
	lv_obj_add_style(qc_code, &theme_style_text, 0);
	lv_obj_set_style_text_font(qc_code, &font_ui_64_bold, 0);
	lv_obj_set_style_text_align(qc_code, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_text_letter_space(qc_code, 8, 0);
	lv_obj_set_style_pad_top(qc_code, 36, 0);

	qc_timer = lv_timer_create(qc_timer_cb, QC_POLL_MS, NULL);
	lv_timer_pause(qc_timer);
	switcher_attach_back_gesture(qc_screen);
}

// User name and password.

static lv_obj_t *login_screen;
static lv_obj_t *user_field;
static lv_obj_t *password_field;
static keyboard_t *login_keyboard;
static char login_user[96], login_password[160];

static void focus_field(lv_obj_t *field) {
	lv_obj_t *other = field == user_field ? password_field : user_field;
	keyboard_set_field(login_keyboard, field);
	lv_obj_add_state(field, LV_STATE_FOCUSED);
	lv_obj_remove_state(other, LV_STATE_FOCUSED);
	keyboard_show_caret(field, true);
	keyboard_show_caret(other, false);
}

static void field_focus_cb(lv_event_t *e) { focus_field(lv_event_get_target(e)); }

static bool login_work(void *arg) {
	(void)arg;
	bool ok = jellyfin_login_password(login_user, login_password);
	memset(login_password, 0, sizeof(login_password));
	return ok;
}

static void login_done(bool ok, void *arg) {
	(void)arg;
	if (ok) {
		signed_in();
	} else {
		show_error();
	}
}

static void login_accept_cb(lv_event_t *e) {
	(void)e;
	snprintf(login_user, sizeof(login_user), "%s", lv_textarea_get_text(user_field));
	snprintf(login_password, sizeof(login_password), "%s", lv_textarea_get_text(password_field));
	lv_textarea_set_text(password_field, "");
	if (!login_user[0]) {
		gui_notify_popup("credentials_required");
		return;
	}
	run_task("jellyfin_signing_in", login_work, login_done, NULL);
}

static lv_obj_t *make_field(lv_obj_t *parent, gui_config_t *cfg, const char *placeholder, int y) {
	lv_obj_t *field = lv_textarea_create(parent);
	lv_textarea_set_one_line(field, true);
	lv_textarea_set_placeholder_text(field, tr(placeholder));
	lv_obj_set_size(field, cfg->screen_width - 2 * cfg->padding, 62);
	lv_obj_set_scrollbar_mode(field, LV_SCROLLBAR_MODE_OFF);
	lv_obj_align(field, LV_ALIGN_TOP_LEFT, cfg->padding, y);
	lv_obj_add_style(field, &theme_style_card, 0);
	lv_obj_set_style_radius(field, 12, 0);
	lv_obj_set_style_border_width(field, 0, 0);
	lv_obj_set_style_shadow_width(field, 0, 0);
	lv_obj_set_style_pad_all(field, 14, 0);
	lv_obj_set_style_text_font(field, &font_ui_24, 0);
	keyboard_style_caret(field);
	lv_obj_add_event_cb(field, field_focus_cb, LV_EVENT_CLICKED, NULL);
	return field;
}

static void build_login_screen(gui_config_t *cfg) {
	login_screen = lv_obj_create(NULL);
	lv_obj_add_style(login_screen, &theme_style_screen, 0);
	settingsrow_title(login_screen, cfg, "jellyfin_sign_in_password");
	int top = settingsrow_content_top(cfg);
	user_field = make_field(login_screen, cfg, "jellyfin_user_name", top);
	password_field = make_field(login_screen, cfg, "password", top + 78);
	keyboard_style_password(password_field, 0);
	login_keyboard =
		keyboard_create(login_screen, cfg->screen_width, 316, user_field, NULL, "ok", login_accept_cb, NULL);
	switcher_attach_back_gesture(login_screen);
}

static void password_row_cb(lv_event_t *e) {
	(void)e;
	lv_textarea_set_text(user_field, "");
	lv_textarea_set_text(password_field, "");
	lv_textarea_set_password_mode(password_field, true);
	keyboard_reset(login_keyboard);
	focus_field(user_field);
	switch_screen(login_screen);
}

// Signing out.

static bool logout_work(void *arg) {
	(void)arg;
	jellyfin_logout();
	return true;
}

static void logout_done(bool ok, void *arg) {
	(void)ok;
	(void)arg;
	toast_success("signed_out");
	refresh();
	if (on_changed) {
		on_changed();
	}
}

static void do_logout(void *user) {
	(void)user;
	run_task(NULL, logout_work, logout_done, NULL);
}

static void signout_row_cb(lv_event_t *e) {
	(void)e;
	confirm_show(tr("jellyfin_sign_out"), NULL, tr("jellyfin_sign_out"), do_logout, NULL);
}

// ---------------------------------------------------------------------------
// Quality
// ---------------------------------------------------------------------------

static void quality_refresh(void) {
	jellyfin_info_t info;
	jellyfin_info(&info);
	for (int i = 0; i < 5; i++) {
		bool on = QUALITY[i] == info.quality;
		lv_obj_set_style_bg_color(quality_pills[i], on ? theme()->accent : theme()->surface_pressed, 0);
		lv_obj_set_style_text_color(lv_obj_get_child(quality_pills[i], 0), on ? lv_color_white() : theme()->text_primary,
									0);
	}
}

static void quality_pick_cb(lv_event_t *e) {
	if (switcher_back_drag_active()) {
		return;
	}
	jellyfin_set_quality((int)(intptr_t)lv_event_get_user_data(e));
	quality_refresh();
}

static void build_quality_card(lv_obj_t *container) {
	lv_obj_t *card = lv_obj_create(container);
	lv_obj_set_width(card, lv_pct(100));
	lv_obj_set_height(card, LV_SIZE_CONTENT);
	lv_obj_add_style(card, &theme_style_card, 0);
	lv_obj_set_style_radius(card, 12, 0);
	lv_obj_set_style_border_width(card, 0, 0);
	lv_obj_set_style_shadow_width(card, 0, 0);
	lv_obj_set_style_pad_all(card, 20, 0);
	lv_obj_set_style_pad_row(card, 18, 0);
	lv_obj_set_scrollable(card, false);
	lv_obj_set_event_bubble(card, true);
	lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);

	lv_obj_t *name = lv_label_create(card);
	lv_label_set_text(name, tr("audio_quality"));
	lv_obj_add_style(name, &theme_style_text, 0);
	lv_obj_set_style_text_font(name, &font_ui_24, 0);

	lv_obj_t *pills = lv_obj_create(card);
	lv_obj_set_size(pills, lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_set_style_bg_opa(pills, 0, 0);
	lv_obj_set_style_border_width(pills, 0, 0);
	lv_obj_set_style_pad_all(pills, 0, 0);
	lv_obj_set_style_pad_gap(pills, 12, 0);
	lv_obj_set_scrollable(pills, false);
	lv_obj_set_event_bubble(pills, true);
	lv_obj_set_flex_flow(pills, LV_FLEX_FLOW_ROW_WRAP);

	for (int i = 0; i < 5; i++) {
		lv_obj_t *btn = lv_btn_create(pills);
		lv_obj_set_size(btn, LV_SIZE_CONTENT, 56);
		lv_obj_set_style_pad_hor(btn, 22, 0);
		lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
		lv_obj_set_style_shadow_width(btn, 0, 0);
		lv_obj_set_style_border_width(btn, 0, 0);
		lv_obj_add_event_cb(btn, quality_pick_cb, LV_EVENT_CLICKED, (void *)(intptr_t)QUALITY[i]);
		lv_obj_t *label = lv_label_create(btn);
		lv_label_set_text(label, tr(QUALITY_NAME[i]));
		lv_obj_set_style_text_font(label, &font_ui_22, 0);
		lv_obj_center(label);
		quality_pills[i] = btn;
	}

	lv_obj_t *note = lv_label_create(card);
	lv_obj_set_width(note, lv_pct(100));
	lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
	lv_obj_add_style(note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(note, &font_ui_18, 0);
	lv_label_set_text(note, tr("msrv_quality_note"));
}

// ---------------------------------------------------------------------------
// The page
// ---------------------------------------------------------------------------

static void refresh(void) {
	jellyfin_info_t info;
	jellyfin_info(&info);
	lv_label_set_text(server_value, info.server[0] ? info.server : tr("not_set"));
	lv_label_set_text(tailnet_value, info.tailnet[0] ? info.tailnet : tr("not_set"));
	bool have_server = info.server[0] != '\0';
	lv_obj_set_hidden(qc_row, !have_server || info.signed_in);
	lv_obj_set_hidden(password_row, !have_server || info.signed_in);
	lv_obj_set_hidden(library_row, !info.signed_in);
	lv_obj_set_hidden(signout_row, !info.signed_in);
	if (info.signed_in) {
		lv_label_set_text(signout_value, info.user);
		const char *lib = info.library_name;
		lv_label_set_text(library_value, !lib[0] ? tr("not_set") : strcmp(lib, "*") == 0 ? tr("jellyfin_all_music") : lib);
	}
	quality_refresh();
}

static void loaded_cb(lv_event_t *e) {
	(void)e;
	refresh();
}

void jellyfinsetup_open(void) {
	refresh();
	switch_screen(jellyfinsetup_screen);
}

void jellyfinsetup_init(gui_config_t *cfg, void (*changed)(void)) {
	g_cfg = cfg;
	on_changed = changed;

	jellyfinsetup_screen = lv_obj_create(NULL);
	lv_obj_t *c = settingsrow_page(jellyfinsetup_screen, cfg, "jellyfin_settings");

	settingsrow_add(c, "jellyfin_server", &server_value, server_row_cb, NULL);
	settingsrow_add(c, "jellyfin_away_address", &tailnet_value, tailnet_row_cb, NULL);
	qc_row = settingsrow_add(c, "jellyfin_sign_in_qc", NULL, qc_row_cb, NULL);
	password_row = settingsrow_add(c, "jellyfin_sign_in_password", NULL, password_row_cb, NULL);
	library_row = settingsrow_add(c, "jellyfin_library", &library_value, library_row_cb, NULL);
	build_quality_card(c);
	signout_row = settingsrow_add(c, "jellyfin_sign_out", &signout_value, signout_row_cb, NULL);

	build_entry_screen(cfg);
	build_library_screen(cfg);
	build_qc_screen(cfg);
	build_login_screen(cfg);

	lv_obj_add_event_cb(jellyfinsetup_screen, loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	theme_register_refresh(quality_refresh);
	switcher_attach_back_gesture(jellyfinsetup_screen);
	refresh();
}
