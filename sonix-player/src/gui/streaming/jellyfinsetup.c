#include "jellyfinsetup.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "lvgl/lvgl.h"

#include "src/gui/fonts/fonts.h"
#include "src/gui/shell/confirm.h"
#include "src/gui/shell/gui.h"
#include "src/gui/shell/keyboard.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/gui/streaming/msrvui.h"
#include "src/system/core/lang.h"
#include "src/system/streaming/jellyfin.h"

// Jellyfin's own settings: where the server is, signing in, which library,
// quality. Everything that talks to the server goes through msrvui_run().

lv_obj_t *jellyfinsetup_screen;

static void (*on_changed)(void);

static lv_obj_t *server_value;
static lv_obj_t *tailnet_value;
static lv_obj_t *qc_row;
static lv_obj_t *password_row;
static lv_obj_t *library_row;
static lv_obj_t *library_value;
static lv_obj_t *signout_row;
static lv_obj_t *signout_value;
static msrvui_quality_t *quality;
static msrvui_quality_t *dl_quality;

static void refresh(void);

static void changed(void) {
	if (on_changed) {
		on_changed();
	}
}

static void show_error(void) {
	const char *e = jellyfin_ops.last_error();
	toast_error(e ? e : "msrv_server_error");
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
	changed();
	if (text[0]) {
		msrvui_run("jellyfin_checking_server", probe_work, probe_done, NULL);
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
	msrvui_entry_open("jellyfin_server", "jellyfin_server_note", info.server, jellyfinsetup_screen, server_accepted);
}

static void tailnet_row_cb(lv_event_t *e) {
	(void)e;
	jellyfin_info_t info;
	jellyfin_info(&info);
	msrvui_entry_open("jellyfin_away_address", "jellyfin_away_note", info.tailnet, jellyfinsetup_screen,
					  tailnet_accepted);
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
	changed();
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
	if (library_count == 1) { // one library: nothing to ask
		jellyfin_set_library(libraries[0].id, libraries[0].name);
		refresh();
		changed();
		return;
	}
	lv_obj_clean(library_list);
	for (int i = 0; i < library_count; i++) {
		lv_obj_t *row = settingsrow_add(library_list, "jellyfin_all_music", NULL, library_pick_cb, (void *)(intptr_t)i);
		if (libraries[i].name[0]) {
			lv_label_set_text(settingsrow_name_label(row), libraries[i].name);
		}
	}
	switch_screen(library_screen);
}

static void choose_library(void) { msrvui_run("loading", libraries_work, libraries_done, NULL); }

static void library_row_cb(lv_event_t *e) {
	(void)e;
	choose_library();
}

// ---------------------------------------------------------------------------
// Signing in
// ---------------------------------------------------------------------------

static void signed_in(void) {
	toast_success("signed_in");
	refresh();
	choose_library();
}

static char qc_code[16];

static bool qc_begin_work(void *arg) {
	(void)arg;
	return jellyfin_qc_begin(qc_code, sizeof(qc_code));
}

static void qc_finished(bool ok) {
	if (ok) {
		signed_in();
	} else {
		const char *e = jellyfin_ops.last_error();
		if (e) {
			toast_error(e);
		}
	}
}

static void qc_begin_done(bool ok, void *arg) {
	(void)arg;
	if (!ok) {
		show_error();
		return;
	}
	msrvui_code_open("jellyfin_quick_connect", "jellyfin_qc_note", qc_code, jellyfinsetup_screen, jellyfin_qc_poll,
					 qc_finished);
}

static void qc_row_cb(lv_event_t *e) {
	(void)e;
	msrvui_run("jellyfin_checking_server", qc_begin_work, qc_begin_done, NULL);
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
		switch_screen(jellyfinsetup_screen);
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
	msrvui_run("jellyfin_signing_in", login_work, login_done, NULL);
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
	changed();
}

static void do_logout(void *user) {
	(void)user;
	msrvui_run(NULL, logout_work, logout_done, NULL);
}

static void signout_row_cb(lv_event_t *e) {
	(void)e;
	confirm_show(tr("jellyfin_sign_out"), NULL, tr("jellyfin_sign_out"), do_logout, NULL);
}

// ---------------------------------------------------------------------------
// The page
// ---------------------------------------------------------------------------

static int quality_get(void) {
	jellyfin_info_t info;
	jellyfin_info(&info);
	return info.quality;
}

static int dl_quality_get(void) {
	jellyfin_info_t info;
	jellyfin_info(&info);
	return info.dl_quality;
}

static void quality_refresh(void) {
	msrvui_quality_refresh(quality);
	msrvui_quality_refresh(dl_quality);
}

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
		lv_label_set_text(library_value, !lib[0]				  ? tr("not_set")
										 : strcmp(lib, "*") == 0 ? tr("jellyfin_all_music")
																 : lib);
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

void jellyfinsetup_init(gui_config_t *cfg, void (*changed_cb)(void)) {
	on_changed = changed_cb;
	msrvui_init(cfg);

	jellyfinsetup_screen = lv_obj_create(NULL);
	lv_obj_t *c = settingsrow_page(jellyfinsetup_screen, cfg, "jellyfin_settings");

	settingsrow_add(c, "jellyfin_server", &server_value, server_row_cb, NULL);
	settingsrow_add(c, "jellyfin_away_address", &tailnet_value, tailnet_row_cb, NULL);
	qc_row = settingsrow_add(c, "jellyfin_sign_in_qc", NULL, qc_row_cb, NULL);
	password_row = settingsrow_add(c, "jellyfin_sign_in_password", NULL, password_row_cb, NULL);
	library_row = settingsrow_add(c, "jellyfin_library", &library_value, library_row_cb, NULL);
	quality = msrvui_quality_card(c, "audio_quality", "msrv_quality_note", quality_get, jellyfin_set_quality);
	dl_quality = msrvui_quality_card(c, "msrv_download_quality", "msrv_download_quality_note", dl_quality_get,
									 jellyfin_set_download_quality);
	signout_row = settingsrow_add(c, "jellyfin_sign_out", &signout_value, signout_row_cb, NULL);

	library_screen = lv_obj_create(NULL);
	library_list = settingsrow_page(library_screen, cfg, "jellyfin_library");
	switcher_attach_back_gesture(library_screen);
	build_login_screen(cfg);

	lv_obj_add_event_cb(jellyfinsetup_screen, loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	theme_register_refresh(quality_refresh);
	switcher_attach_back_gesture(jellyfinsetup_screen);
	refresh();
}
