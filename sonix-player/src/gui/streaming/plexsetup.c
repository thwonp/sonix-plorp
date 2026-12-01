#include "plexsetup.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "lvgl/lvgl.h"

#include "src/gui/shell/confirm.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/gui/streaming/msrvui.h"
#include "src/system/core/lang.h"
#include "src/system/streaming/plex.h"

lv_obj_t *plexsetup_screen;

static void (*on_changed)(void);

static lv_obj_t *signin_row;
static lv_obj_t *server_row;
static lv_obj_t *server_value;
static lv_obj_t *tailnet_value;
static lv_obj_t *library_row;
static lv_obj_t *library_value;
static lv_obj_t *signout_row;
static lv_obj_t *signout_value;
static msrvui_quality_t *quality;
static msrvui_quality_t *dl_quality;

static void refresh(void);
static void choose_server(void);

static void changed(void) {
	if (on_changed) {
		on_changed();
	}
}

static void show_error(void) {
	const char *e = plex_ops.last_error();
	toast_error(e ? e : "msrv_server_error");
}

// ---------------------------------------------------------------------------
// A list to pick from (servers, libraries)
// ---------------------------------------------------------------------------

static lv_obj_t *pick_screen;
static lv_obj_t *pick_list;

static void open_pick(const char *title_key, const char *const *names, int count, lv_event_cb_t cb) {
	lv_label_set_text(settingsrow_page_title(pick_screen), tr(title_key));
	lv_obj_clean(pick_list);
	for (int i = 0; i < count; i++) {
		lv_obj_t *row = settingsrow_add(pick_list, "plex_server", NULL, cb, (void *)(intptr_t)i);
		lv_label_set_text(settingsrow_name_label(row), names[i]);
	}
	switch_screen(pick_screen);
}

// ---------------------------------------------------------------------------
// Library
// ---------------------------------------------------------------------------

static plex_library_t libraries[PLEX_MAX_LIBRARIES];
static int library_count;

static bool libraries_work(void *arg) {
	(void)arg;
	library_count = plex_libraries(libraries, PLEX_MAX_LIBRARIES);
	return library_count >= 0;
}

static void library_pick_cb(lv_event_t *e) {
	int i = (int)(intptr_t)lv_event_get_user_data(e);
	if (i < 0 || i >= library_count) {
		return;
	}
	plex_set_library(libraries[i].id, libraries[i].name);
	refresh();
	switch_screen(plexsetup_screen);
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
	if (library_count == 1) {
		plex_set_library(libraries[0].id, libraries[0].name);
		refresh();
		changed();
		return;
	}
	const char *names[PLEX_MAX_LIBRARIES];
	for (int i = 0; i < library_count; i++) {
		names[i] = libraries[i].name;
	}
	open_pick("jellyfin_library", names, library_count, library_pick_cb);
}

static void choose_library(void) { msrvui_run("loading", libraries_work, libraries_done, NULL); }

static void library_row_cb(lv_event_t *e) {
	(void)e;
	choose_library();
}

// ---------------------------------------------------------------------------
// Server
// ---------------------------------------------------------------------------

static plex_server_t servers[PLEX_MAX_SERVERS];
static int server_count;

static bool servers_work(void *arg) {
	(void)arg;
	server_count = plex_servers(servers, PLEX_MAX_SERVERS);
	return server_count >= 0;
}

static void server_chosen(int i) {
	plex_set_server(servers[i].id);
	refresh();
	changed();
	choose_library();
}

static void server_pick_cb(lv_event_t *e) {
	int i = (int)(intptr_t)lv_event_get_user_data(e);
	if (i < 0 || i >= server_count) {
		return;
	}
	switch_screen(plexsetup_screen);
	server_chosen(i);
}

static void servers_done(bool ok, void *arg) {
	(void)arg;
	if (!ok) {
		show_error();
		return;
	}
	if (server_count == 0) {
		toast_error("plex_no_server");
		return;
	}
	if (server_count == 1) {
		server_chosen(0);
		return;
	}
	const char *names[PLEX_MAX_SERVERS];
	for (int i = 0; i < server_count; i++) {
		names[i] = servers[i].name;
	}
	open_pick("plex_server", names, server_count, server_pick_cb);
}

static void choose_server(void) { msrvui_run("loading", servers_work, servers_done, NULL); }

static void server_row_cb(lv_event_t *e) {
	(void)e;
	choose_server();
}

static void tailnet_accepted(const char *text) {
	plex_set_tailnet(text);
	refresh();
}

static void tailnet_row_cb(lv_event_t *e) {
	(void)e;
	plex_info_t info;
	plex_info(&info);
	msrvui_entry_open("jellyfin_away_address", "plex_away_note", info.tailnet, plexsetup_screen, tailnet_accepted);
}

// ---------------------------------------------------------------------------
// Signing in and out
// ---------------------------------------------------------------------------

static char pin[16];

static bool pin_begin_work(void *arg) {
	(void)arg;
	return plex_pin_begin(pin, sizeof(pin));
}

static void pin_finished(bool ok) {
	if (ok) {
		toast_success("signed_in");
		refresh();
		choose_server();
	} else {
		const char *e = plex_ops.last_error();
		if (e) {
			toast_error(e);
		}
	}
}

static void pin_begin_done(bool ok, void *arg) {
	(void)arg;
	if (!ok) {
		show_error();
		return;
	}
	msrvui_code_open("plex_sign_in", "plex_link_note", pin, plexsetup_screen, plex_pin_poll, pin_finished);
}

static void signin_row_cb(lv_event_t *e) {
	(void)e;
	msrvui_run("jellyfin_checking_server", pin_begin_work, pin_begin_done, NULL);
}

static void do_logout(void *user) {
	(void)user;
	plex_logout();
	toast_success("signed_out");
	refresh();
	changed();
}

static void signout_row_cb(lv_event_t *e) {
	(void)e;
	confirm_show(tr("jellyfin_sign_out"), NULL, tr("jellyfin_sign_out"), do_logout, NULL);
}

// ---------------------------------------------------------------------------
// The page
// ---------------------------------------------------------------------------

static int quality_get(void) {
	plex_info_t info;
	plex_info(&info);
	return info.quality;
}

static int dl_quality_get(void) {
	plex_info_t info;
	plex_info(&info);
	return info.dl_quality;
}

static void quality_refresh(void) {
	msrvui_quality_refresh(quality);
	msrvui_quality_refresh(dl_quality);
}

static void refresh(void) {
	plex_info_t info;
	plex_info(&info);
	lv_obj_set_hidden(signin_row, info.signed_in);
	lv_obj_set_hidden(server_row, !info.signed_in);
	lv_obj_set_hidden(library_row, !info.have_server);
	lv_obj_set_hidden(signout_row, !info.signed_in);
	lv_label_set_text(server_value, info.server_name[0] ? info.server_name : tr("not_set"));
	lv_label_set_text(tailnet_value, info.tailnet[0] ? info.tailnet : tr("not_set"));
	lv_label_set_text(library_value, info.library_name[0] ? info.library_name : tr("not_set"));
	lv_label_set_text(signout_value, info.user);
	quality_refresh();
}

static void loaded_cb(lv_event_t *e) {
	(void)e;
	refresh();
}

void plexsetup_open(void) {
	refresh();
	switch_screen(plexsetup_screen);
}

void plexsetup_init(gui_config_t *cfg, void (*changed_cb)(void)) {
	on_changed = changed_cb;
	msrvui_init(cfg);

	plexsetup_screen = lv_obj_create(NULL);
	lv_obj_t *c = settingsrow_page(plexsetup_screen, cfg, "plex_settings");
	signin_row = settingsrow_add(c, "plex_sign_in", NULL, signin_row_cb, NULL);
	server_row = settingsrow_add(c, "plex_server", &server_value, server_row_cb, NULL);
	settingsrow_add(c, "jellyfin_away_address", &tailnet_value, tailnet_row_cb, NULL);
	library_row = settingsrow_add(c, "jellyfin_library", &library_value, library_row_cb, NULL);
	quality = msrvui_quality_card(c, "audio_quality", "msrv_quality_note", quality_get, plex_set_quality);
	dl_quality = msrvui_quality_card(c, "msrv_download_quality", "msrv_download_quality_note", dl_quality_get,
									 plex_set_download_quality);
	signout_row = settingsrow_add(c, "jellyfin_sign_out", &signout_value, signout_row_cb, NULL);

	pick_screen = lv_obj_create(NULL);
	pick_list = settingsrow_page(pick_screen, cfg, "plex_server");
	switcher_attach_back_gesture(pick_screen);

	lv_obj_add_event_cb(plexsetup_screen, loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	theme_register_refresh(quality_refresh);
	switcher_attach_back_gesture(plexsetup_screen);
	refresh();
}
