#include "timeline.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/system/core/lang.h"

static lv_obj_t *timeline_screen;
static lv_obj_t *timeline_list;
static timeline_load_fn current_load;
static timeline_go_fn current_go;
static timeline_row_t *rows; // while the page is open
static int row_count;

// Today: the time. Another day: the date and the time.
static void when_text(long long at, char *out, size_t size) {
	out[0] = '\0';
	if (at <= 0) {
		return;
	}
	time_t when = (time_t)at;
	time_t now = time(NULL);
	struct tm tw, tn;
	if (!localtime_r(&when, &tw) || !localtime_r(&now, &tn)) {
		return;
	}
	if (tw.tm_year == tn.tm_year && tw.tm_yday == tn.tm_yday) {
		snprintf(out, size, "%02d:%02d", tw.tm_hour, tw.tm_min);
	} else {
		static const char *const MONTHS[12] = {"podcast_january", "podcast_february", "podcast_march",
											   "podcast_april",	  "podcast_may",	  "podcast_june",
											   "podcast_july",	  "podcast_august",	  "podcast_september",
											   "podcast_october", "podcast_november", "podcast_december"};
		snprintf(out, size, "%d %s, %02d:%02d", tw.tm_mday, tr(MONTHS[tw.tm_mon % 12]), tw.tm_hour, tw.tm_min);
	}
}

// h:mm:ss or m:ss, the way the player's clock reads.
static void position_text(double seconds, char *out, size_t size) {
	int s = seconds > 0 ? (int)seconds : 0;
	if (s >= 3600) {
		snprintf(out, size, "%d:%02d:%02d", s / 3600, (s / 60) % 60, s % 60);
	} else {
		snprintf(out, size, "%d:%02d", s / 60, s % 60);
	}
}

static void row_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	if (!rows || index < 0 || index >= row_count || !current_go) {
		return;
	}
	current_go(&rows[index]);
	switch_screen(player_screen);
}

static lv_obj_t *row_label(lv_obj_t *row, const char *text, const lv_font_t *font, lv_style_t *style) {
	lv_obj_t *label = lv_label_create(row);
	lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
	lv_obj_set_width(label, lv_pct(100));
	lv_obj_set_height(label, lv_font_get_line_height(font));
	lv_label_set_text(label, text);
	lv_obj_add_style(label, style, 0);
	lv_obj_set_style_text_font(label, font, 0);
	lv_obj_set_event_bubble(label, true);
	return label;
}

static void loaded_cb(lv_event_t *e) {
	(void)e;
	lv_obj_clean(timeline_list);
	if (!rows) {
		rows = malloc(sizeof(*rows) * TIMELINE_SHOWN);
	}
	row_count = rows && current_load ? current_load(rows, TIMELINE_SHOWN) : 0;
	if (row_count == 0) {
		lv_obj_t *empty = lv_label_create(timeline_list);
		lv_label_set_text(empty, tr("timeline_empty"));
		lv_label_set_long_mode(empty, LV_LABEL_LONG_WRAP);
		lv_obj_set_width(empty, lv_pct(100));
		lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
		lv_obj_add_style(empty, &theme_style_text_dim, 0);
		lv_obj_set_style_text_font(empty, &font_ui_22, 0);
		return;
	}
	static const char *const KINDS[3] = {"timeline_play", "timeline_pause", "timeline_upnext"};
	for (int i = 0; i < row_count; i++) {
		const timeline_row_t *t = &rows[i];
		lv_obj_t *row = lv_btn_create(timeline_list);
		lv_obj_set_size(row, lv_pct(100), LV_SIZE_CONTENT);
		lv_obj_add_style(row, &theme_style_card, 0);
		lv_obj_add_style(row, &theme_style_card_pressed, LV_STATE_PRESSED);
		lv_obj_set_style_radius(row, 12, 0);
		lv_obj_set_style_border_width(row, 0, 0);
		lv_obj_set_style_shadow_width(row, 0, 0);
		lv_obj_set_style_pad_hor(row, 14, 0);
		lv_obj_set_style_pad_ver(row, 10, 0);
		lv_obj_set_style_pad_row(row, 4, 0);
		lv_obj_set_flex_flow(row, LV_FLEX_FLOW_COLUMN);
		lv_obj_set_scrollable(row, false);
		lv_obj_set_event_bubble(row, true);
		lv_obj_add_event_cb(row, row_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

		// What happened and where; under it, when.
		char where[32];
		position_text(t->seconds, where, sizeof(where));
		char head[160];
		snprintf(head, sizeof(head), "%s \xC2\xB7 %s%s%s", tr(KINDS[(int)t->kind % 3]), where,
				 t->label[0] ? " \xC2\xB7 " : "", t->label);
		row_label(row, head, &font_ui_20, &theme_style_text);
		char when[64];
		when_text(t->at, when, sizeof(when));
		if (when[0]) {
			row_label(row, when, &font_ui_16, &theme_style_text_dim);
		}
	}
}

static void unloaded_cb(lv_event_t *e) {
	(void)e;
	lv_obj_clean(timeline_list);
	free(rows);
	rows = NULL;
	row_count = 0;
}

void timeline_open(timeline_load_fn load, timeline_go_fn go) {
	current_load = load;
	current_go = go;
	player_sheet_close(false);
	switch_screen(timeline_screen);
	switcher_set_player_return(timeline_screen);
}

void timeline_init(gui_config_t *cfg) {
	timeline_screen = lv_obj_create(NULL);
	timeline_list = settingsrow_page(timeline_screen, cfg, "timeline");
	lv_obj_add_event_cb(timeline_screen, loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_add_event_cb(timeline_screen, unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
	switcher_attach_back_gesture(timeline_screen);
	player_sheet_attach_drag(timeline_screen, true);
}
