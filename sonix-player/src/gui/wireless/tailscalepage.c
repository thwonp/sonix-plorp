#include "tailscalepage.h"

#include <stdio.h>
#include <string.h>

#include "lvgl/lvgl.h"

#include "src/gui/fonts/fonts.h"
#include "src/gui/shell/confirm.h"
#include "src/gui/shell/gui.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/wireless/wifisettings.h"
#include "src/system/core/lang.h"
#include "src/system/net/tailscale.h"
#include "src/system/net/wifi.h"

lv_obj_t *tailscale_screen;

#define TS_POLL_MS 500
#define QR_SIZE 220

static lv_obj_t *toggle;
static lv_obj_t *status_label;
static lv_obj_t *qr;
static lv_obj_t *url_label;
static lv_obj_t *name_row;
static lv_obj_t *name_value;
static lv_obj_t *ip_row;
static lv_obj_t *ip_value;
static lv_obj_t *signout_row;
static lv_obj_t *wifi_row;
static lv_timer_t *poll_timer;
static char shown_url[256];

static void hide(lv_obj_t *obj) { lv_obj_set_hidden(obj, true); }
static void set_shown(lv_obj_t *obj, bool shown) { lv_obj_set_hidden(obj, !shown); }

static bool wifi_is_connected(void) {
	wifi_status_t s;
	wifi_get_status(&s);
	return s.state == WIFI_STATE_CONNECTED && s.ip[0] != '\0';
}

static void refresh(void) {
	ts_status_t s;
	tailscale_status(&s);

	if (tailscale_enabled()) {
		lv_obj_add_state(toggle, LV_STATE_CHECKED);
	} else {
		lv_obj_remove_state(toggle, LV_STATE_CHECKED);
	}

	bool login = s.state == TS_LOGIN && s.url[0];
	bool on_tailnet = s.state == TS_RUNNING;

	switch (s.state) {
	case TS_OFF:
		lv_label_set_text(status_label, tr("tailscale_off_note"));
		break;
	case TS_INSTALLING:
		lv_label_set_text_fmt(status_label, tr("tailscale_installing"), s.percent < 0 ? 0 : s.percent);
		break;
	case TS_STARTING:
		lv_label_set_text(status_label, tr("turning_on"));
		break;
	case TS_LOGIN:
		lv_label_set_text(status_label, tr(s.url[0] ? "tailscale_sign_in" : "tailscale_waiting_link"));
		break;
	case TS_RUNNING:
		lv_label_set_text(status_label, tr("connected"));
		break;
	case TS_FAILED:
		lv_label_set_text(status_label, tr(s.error[0] ? s.error : "tailscale_daemon_failed"));
		break;
	}

	// The link only changes when a new sign-in starts; redrawing the code on
	// every poll would be wasted work.
	if (login && strcmp(shown_url, s.url) != 0) {
		snprintf(shown_url, sizeof(shown_url), "%s", s.url);
		lv_qrcode_update(qr, shown_url, (uint32_t)strlen(shown_url));
		lv_label_set_text(url_label, shown_url);
	}
	set_shown(qr, login);
	set_shown(url_label, login);

	if (on_tailnet) {
		lv_label_set_text(name_value, s.name);
		lv_label_set_text(ip_value, s.ip);
	}
	set_shown(name_row, on_tailnet && s.name[0]);
	set_shown(ip_row, on_tailnet);
	set_shown(signout_row, on_tailnet);

	// Without Wi-Fi nothing here can happen; say so, and lead to where it gets
	// fixed, like the other network pages. The switch still works: it is a
	// setting, and the daemon starts as soon as there is a network.
	set_shown(wifi_row, !wifi_is_connected() && s.state != TS_OFF && !on_tailnet);
}

static void poll_cb(lv_timer_t *timer) {
	(void)timer;
	refresh();
}

static void toggle_changed_cb(lv_event_t *e) {
	(void)e;
	bool on = lv_obj_has_state(toggle, LV_STATE_CHECKED);
	if (on && !wifi_is_connected()) {
		gui_notify_popup("enable_wi_fi_first");
	}
	tailscale_set_enabled(on);
	refresh();
}

static void do_signout(void *user) {
	(void)user;
	shown_url[0] = '\0';
	tailscale_logout();
}

static void signout_cb(lv_event_t *e) {
	(void)e;
	confirm_show(tr("tailscale_sign_out"), tr("tailscale_sign_out_confirm"), tr("tailscale_sign_out"), do_signout,
				 NULL);
}

static void wifi_row_cb(lv_event_t *e) {
	(void)e;
	switch_screen(wifisettings_screen);
}

static void screen_loaded_cb(lv_event_t *e) {
	(void)e;
	refresh();
	lv_timer_resume(poll_timer);
}

// Leaving the page leaves Tailscale as it is: the switch is the switch.
static void screen_unloaded_cb(lv_event_t *e) {
	(void)e;
	lv_timer_pause(poll_timer);
}

void tailscale_page_init(gui_config_t *cfg) {
	lv_obj_t *container = settingsrow_page(tailscale_screen, cfg, "tailscale");

	settingsrow_toggle(container, "tailscale", &toggle, toggle_changed_cb);

	status_label = lv_label_create(container);
	lv_obj_set_width(status_label, lv_pct(100));
	lv_label_set_long_mode(status_label, LV_LABEL_LONG_WRAP);
	lv_obj_add_style(status_label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(status_label, &font_ui_20, 0);
	lv_obj_set_style_text_align(status_label, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_pad_hor(status_label, 4, 0);
	lv_obj_set_style_pad_top(status_label, 14, 0);

	// The sign-in: a code for a phone, and the link for typing on a computer.
	// Black on white whatever the theme, with a quiet zone, or phones will not
	// read it.
	qr = lv_qrcode_create(container);
	lv_qrcode_set_size(qr, QR_SIZE);
	lv_qrcode_set_dark_color(qr, lv_color_black());
	lv_qrcode_set_light_color(qr, lv_color_white());
	lv_obj_set_style_border_color(qr, lv_color_white(), 0);
	lv_obj_set_style_border_width(qr, 8, 0);
	lv_obj_set_style_align(qr, LV_ALIGN_CENTER, 0);
	lv_obj_set_style_margin_top(qr, 16, 0);
	hide(qr);

	url_label = lv_label_create(container);
	lv_obj_set_width(url_label, lv_pct(100));
	lv_label_set_long_mode(url_label, LV_LABEL_LONG_WRAP);
	lv_obj_add_style(url_label, &theme_style_text, 0);
	lv_obj_set_style_text_font(url_label, &font_ui_20, 0);
	lv_obj_set_style_text_align(url_label, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_pad_top(url_label, 10, 0);
	hide(url_label);

	name_row = settingsrow_add(container, "tailscale_name", &name_value, NULL, NULL);
	lv_obj_set_style_margin_top(name_row, 16, 0);
	hide(name_row);
	ip_row = settingsrow_add(container, "tailscale_address", &ip_value, NULL, NULL);
	hide(ip_row);
	signout_row = settingsrow_action(container, "tailscale_sign_out", signout_cb, NULL);
	hide(signout_row);

	wifi_row = settingsrow_add(container, "wi_fi_settings", NULL, wifi_row_cb, NULL);
	lv_obj_set_style_margin_top(wifi_row, 16, 0);
	hide(wifi_row);

	poll_timer = lv_timer_create(poll_cb, TS_POLL_MS, NULL);
	lv_timer_pause(poll_timer);

	lv_obj_add_event_cb(tailscale_screen, screen_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_add_event_cb(tailscale_screen, screen_unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);

	refresh();
}
