#include "msrvui.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/keyboard.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/system/core/lang.h"

// ---------------------------------------------------------------------------
// Work off the interface thread
// ---------------------------------------------------------------------------

typedef struct {
	bool (*work)(void *arg);
	void (*done)(bool ok, void *arg);
	void *arg;
	bool ok;
	bool busy;
} task_t;

static void task_done_async(void *user) {
	task_t *t = user;
	if (t->busy) {
		toast_busy_end();
	}
	t->done(t->ok, t->arg);
	free(t);
}

static void *task_main(void *user) {
	task_t *t = user;
	t->ok = t->work(t->arg);
	gui_post(task_done_async, t);
	return NULL;
}

void msrvui_run(const char *busy_key, bool (*work)(void *), void (*done)(bool, void *), void *arg) {
	task_t *t = calloc(1, sizeof(*t));
	if (!t) {
		return;
	}
	t->work = work;
	t->done = done;
	t->arg = arg;
	t->busy = busy_key != NULL;
	if (busy_key) {
		toast_busy(busy_key);
	}
	pthread_t th;
	if (pthread_create(&th, NULL, task_main, t) != 0) {
		if (busy_key) {
			toast_busy_end();
		}
		free(t);
		return;
	}
	pthread_detach(th);
}

// ---------------------------------------------------------------------------
// Text entry
// ---------------------------------------------------------------------------

static lv_obj_t *entry_screen;
static lv_obj_t *entry_title;
static lv_obj_t *entry_field;
static lv_obj_t *entry_note;
static keyboard_t *entry_keyboard;
static lv_obj_t *entry_back;
static void (*entry_accept)(const char *text);

static void entry_accept_cb(lv_event_t *e) {
	(void)e;
	char text[200];
	snprintf(text, sizeof(text), "%s", lv_textarea_get_text(entry_field));
	switch_screen(entry_back);
	if (entry_accept) {
		entry_accept(text);
	}
}

static void build_entry_screen(gui_config_t *cfg) {
	entry_screen = lv_obj_create(NULL);
	lv_obj_add_style(entry_screen, &theme_style_screen, 0);
	entry_title = settingsrow_title(entry_screen, cfg, "settings");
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

	entry_keyboard =
		keyboard_create(entry_screen, cfg->screen_width, 316, entry_field, NULL, "ok", entry_accept_cb, NULL);
	switcher_attach_back_gesture(entry_screen);
}

void msrvui_entry_open(const char *title_key, const char *note_key, const char *text, lv_obj_t *back,
					   void (*accept)(const char *text)) {
	lv_label_set_text(entry_title, tr(title_key));
	lv_label_set_text(entry_note, tr(note_key));
	lv_textarea_set_password_mode(entry_field, false);
	lv_textarea_set_text(entry_field, text ? text : "");
	keyboard_reset(entry_keyboard);
	keyboard_set_field(entry_keyboard, entry_field);
	keyboard_show_caret(entry_field, true);
	entry_back = back;
	entry_accept = accept;
	switch_screen(entry_screen);
}

// ---------------------------------------------------------------------------
// User name and password
// ---------------------------------------------------------------------------

static lv_obj_t *login_screen;
static lv_obj_t *login_title;
static lv_obj_t *user_field;
static lv_obj_t *password_field;
static keyboard_t *login_keyboard;
static void (*login_accept)(const char *user, const char *password);

static void focus_field(lv_obj_t *field) {
	lv_obj_t *other = field == user_field ? password_field : user_field;
	keyboard_set_field(login_keyboard, field);
	lv_obj_add_state(field, LV_STATE_FOCUSED);
	lv_obj_remove_state(other, LV_STATE_FOCUSED);
	keyboard_show_caret(field, true);
	keyboard_show_caret(other, false);
}

static void field_focus_cb(lv_event_t *e) { focus_field(lv_event_get_target(e)); }

static void login_accept_cb(lv_event_t *e) {
	(void)e;
	char user[96], password[160];
	snprintf(user, sizeof(user), "%s", lv_textarea_get_text(user_field));
	snprintf(password, sizeof(password), "%s", lv_textarea_get_text(password_field));
	lv_textarea_set_text(password_field, "");
	if (!user[0]) {
		gui_notify_popup("credentials_required");
		return;
	}
	if (login_accept) {
		login_accept(user, password);
	}
	memset(password, 0, sizeof(password));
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
	login_title = settingsrow_title(login_screen, cfg, "jellyfin_sign_in_password");
	int top = settingsrow_content_top(cfg);
	user_field = make_field(login_screen, cfg, "jellyfin_user_name", top);
	password_field = make_field(login_screen, cfg, "password", top + 78);
	keyboard_style_password(password_field, 0);
	login_keyboard =
		keyboard_create(login_screen, cfg->screen_width, 316, user_field, NULL, "ok", login_accept_cb, NULL);
	switcher_attach_back_gesture(login_screen);
}

void msrvui_login_open(const char *title_key, void (*accept)(const char *user, const char *password)) {
	lv_label_set_text(login_title, tr(title_key));
	lv_textarea_set_text(user_field, "");
	lv_textarea_set_text(password_field, "");
	lv_textarea_set_password_mode(password_field, true);
	keyboard_reset(login_keyboard);
	focus_field(user_field);
	login_accept = accept;
	switch_screen(login_screen);
}

// ---------------------------------------------------------------------------
// Quality
// ---------------------------------------------------------------------------

#define QUALITIES 5
static const int QUALITY[QUALITIES] = {0, 320, 256, 192, 128};
static const char *const QUALITY_NAME[QUALITIES] = {"msrv_quality_original", "msrv_quality_320", "msrv_quality_256",
													"msrv_quality_192", "msrv_quality_128"};

struct msrvui_quality {
	lv_obj_t *pills[QUALITIES];
	int (*get)(void);
	void (*set)(int kbps);
};

void msrvui_quality_refresh(msrvui_quality_t *q) {
	int current = q->get();
	for (int i = 0; i < QUALITIES; i++) {
		bool on = QUALITY[i] == current;
		lv_obj_set_style_bg_color(q->pills[i], on ? theme()->accent : theme()->surface_pressed, 0);
		lv_obj_set_style_text_color(lv_obj_get_child(q->pills[i], 0), on ? lv_color_white() : theme()->text_primary, 0);
	}
}

static void quality_pick_cb(lv_event_t *e) {
	if (switcher_back_drag_active()) {
		return;
	}
	msrvui_quality_t *q = lv_event_get_user_data(e);
	lv_obj_t *btn = lv_event_get_current_target(e);
	for (int i = 0; i < QUALITIES; i++) {
		if (q->pills[i] == btn) {
			q->set(QUALITY[i]);
		}
	}
	msrvui_quality_refresh(q);
}

msrvui_quality_t *msrvui_quality_card(lv_obj_t *container, const char *title_key, const char *note_key,
									  int (*get)(void), void (*set)(int kbps)) {
	msrvui_quality_t *q = calloc(1, sizeof(*q)); // one per settings page, for good
	if (!q) {
		return NULL;
	}
	q->get = get;
	q->set = set;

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
	lv_label_set_text(name, tr(title_key));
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

	for (int i = 0; i < QUALITIES; i++) {
		lv_obj_t *btn = lv_btn_create(pills);
		lv_obj_set_size(btn, LV_SIZE_CONTENT, 56);
		lv_obj_set_style_pad_hor(btn, 22, 0);
		lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
		lv_obj_set_style_shadow_width(btn, 0, 0);
		lv_obj_set_style_border_width(btn, 0, 0);
		lv_obj_add_event_cb(btn, quality_pick_cb, LV_EVENT_CLICKED, q);
		lv_obj_t *label = lv_label_create(btn);
		lv_label_set_text(label, tr(QUALITY_NAME[i]));
		lv_obj_set_style_text_font(label, &font_ui_22, 0);
		lv_obj_center(label);
		q->pills[i] = btn;
	}

	lv_obj_t *note = lv_label_create(card);
	lv_obj_set_width(note, lv_pct(100));
	lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
	lv_obj_add_style(note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(note, &font_ui_18, 0);
	lv_label_set_text(note, tr(note_key));

	msrvui_quality_refresh(q);
	return q;
}

// ---------------------------------------------------------------------------
// A code to enter elsewhere
// ---------------------------------------------------------------------------

#define CODE_POLL_MS 3000
#define CODE_GIVE_UP_POLLS 100 // five minutes

static lv_obj_t *code_screen;
static lv_obj_t *code_title;
static lv_obj_t *code_note;
static lv_obj_t *code_label;
static lv_timer_t *code_timer;
static lv_obj_t *code_back;
static bool (*code_poll)(bool *failed);
static void (*code_finished)(bool ok);
static bool code_polling;
static bool code_failed;
static int code_polls;

static void code_end(bool ok) {
	lv_timer_pause(code_timer);
	switch_screen(code_back);
	if (code_finished) {
		code_finished(ok);
	}
}

static bool code_poll_work(void *arg) {
	(void)arg;
	return code_poll(&code_failed);
}

static void code_poll_done(bool ok, void *arg) {
	(void)arg;
	code_polling = false;
	if (lv_screen_active() != code_screen) {
		return; // left with the back gesture: nothing to finish
	}
	if (ok || code_failed) {
		code_end(ok);
	}
}

static void code_timer_cb(lv_timer_t *t) {
	(void)t;
	if (lv_screen_active() != code_screen) {
		lv_timer_pause(code_timer);
		return;
	}
	if (code_polling) {
		return;
	}
	if (++code_polls > CODE_GIVE_UP_POLLS) {
		toast_error("msrv_code_expired");
		code_end(false);
		return;
	}
	code_polling = true;
	code_failed = false;
	msrvui_run(NULL, code_poll_work, code_poll_done, NULL);
}

static void build_code_screen(gui_config_t *cfg) {
	code_screen = lv_obj_create(NULL);
	lv_obj_t *c = settingsrow_page(code_screen, cfg, "settings");
	code_title = settingsrow_page_title(code_screen);

	code_note = lv_label_create(c);
	lv_obj_set_width(code_note, lv_pct(100));
	lv_label_set_long_mode(code_note, LV_LABEL_LONG_WRAP);
	lv_obj_add_style(code_note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(code_note, &font_ui_20, 0);
	lv_obj_set_style_text_align(code_note, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_pad_top(code_note, 20, 0);

	code_label = lv_label_create(c);
	lv_obj_set_width(code_label, lv_pct(100));
	lv_obj_add_style(code_label, &theme_style_text, 0);
	lv_obj_set_style_text_font(code_label, &font_ui_64_bold, 0);
	lv_obj_set_style_text_align(code_label, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_text_letter_space(code_label, 8, 0);
	lv_obj_set_style_pad_top(code_label, 36, 0);

	code_timer = lv_timer_create(code_timer_cb, CODE_POLL_MS, NULL);
	lv_timer_pause(code_timer);
	switcher_attach_back_gesture(code_screen);
}

void msrvui_code_open(const char *title_key, const char *note_key, const char *code, lv_obj_t *back,
					  bool (*poll)(bool *failed), void (*finished)(bool ok)) {
	if (code_title) {
		lv_label_set_text(code_title, tr(title_key));
	}
	lv_label_set_text(code_note, tr(note_key));
	lv_label_set_text(code_label, code);
	code_back = back;
	code_poll = poll;
	code_finished = finished;
	code_polls = 0;
	code_polling = false;
	switch_screen(code_screen);
	lv_timer_resume(code_timer);
}

void msrvui_init(gui_config_t *cfg) {
	static bool done;
	if (done) {
		return;
	}
	done = true;
	build_entry_screen(cfg);
	build_login_screen(cfg);
	build_code_screen(cfg);
}

// ---------------------------------------------------------------------------
// search
// ---------------------------------------------------------------------------

#define SEARCH_KINDS_MAX 3
#define SEARCH_PAGES_MAX 2

struct msrvui_search {
	lv_obj_t *screen;
	lv_obj_t *field;
	lv_obj_t *clear_btn;
	keyboard_t *keyboard;
	lv_obj_t *pills[SEARCH_KINDS_MAX];
	int kind_count;
	int kind;
	void (*accept)(int kind, const char *text);
};

static msrvui_search_t search_pages[SEARCH_PAGES_MAX];
static int search_page_count;

static void search_paint(msrvui_search_t *s) {
	for (int i = 0; i < s->kind_count; i++) {
		bool on = i == s->kind;
		lv_obj_set_style_bg_color(s->pills[i], on ? theme()->accent : theme()->surface_pressed, 0);
		lv_obj_set_style_text_color(lv_obj_get_child(s->pills[i], 0), on ? lv_color_white() : theme()->text_primary, 0);
	}
}

static void search_paint_all(void) {
	for (int i = 0; i < search_page_count; i++) {
		search_paint(&search_pages[i]);
	}
}

static void search_pill_cb(lv_event_t *e) {
	lv_obj_t *pill = lv_event_get_current_target(e);
	msrvui_search_t *s = lv_event_get_user_data(e);
	for (int i = 0; i < s->kind_count; i++) {
		if (s->pills[i] == pill) {
			s->kind = i;
		}
	}
	search_paint(s);
}

static void search_refresh_clear(msrvui_search_t *s) {
	const char *text = lv_textarea_get_text(s->field);
	lv_obj_set_hidden(s->clear_btn, !(text && text[0]));
}

static void search_changed_cb(lv_event_t *e) { search_refresh_clear(lv_event_get_user_data(e)); }

static void search_focus(msrvui_search_t *s) {
	keyboard_reset(s->keyboard);
	lv_obj_add_state(s->field, LV_STATE_FOCUSED);
	lv_obj_send_event(s->field, LV_EVENT_FOCUSED, NULL);
	search_refresh_clear(s);
}

static void search_clear_cb(lv_event_t *e) {
	msrvui_search_t *s = lv_event_get_user_data(e);
	lv_textarea_set_text(s->field, "");
	search_focus(s);
}

static void search_accept_cb(lv_event_t *e) {
	msrvui_search_t *s = lv_event_get_user_data(e);
	const char *text = lv_textarea_get_text(s->field);
	if (text && *text && s->accept) {
		s->accept(s->kind, text);
	}
}

void msrvui_search_open(msrvui_search_t *s) {
	if (!s) {
		return;
	}
	lv_textarea_set_text(s->field, "");
	search_focus(s);
	switch_screen(s->screen);
}

msrvui_search_t *msrvui_search_create(gui_config_t *cfg, const char *placeholder_key, const char *const *kind_keys,
									  int kind_count, void (*accept)(int kind, const char *text)) {
	if (search_page_count >= SEARCH_PAGES_MAX) {
		return NULL;
	}
	msrvui_search_t *s = &search_pages[search_page_count++];
	memset(s, 0, sizeof(*s));
	s->kind_count = kind_count < SEARCH_KINDS_MAX ? kind_count : SEARCH_KINDS_MAX;
	s->accept = accept;

	s->screen = lv_obj_create(NULL);
	lv_obj_add_style(s->screen, &theme_style_screen, 0);
	settingsrow_title(s->screen, cfg, "search_2");
	int top = settingsrow_content_top(cfg);

	s->field = lv_textarea_create(s->screen);
	lv_textarea_set_one_line(s->field, true);
	lv_textarea_set_placeholder_text(s->field, tr(placeholder_key));
	lv_obj_set_size(s->field, cfg->screen_width - 2 * cfg->padding, 62);
	lv_obj_set_scrollbar_mode(s->field, LV_SCROLLBAR_MODE_OFF);
	lv_obj_align(s->field, LV_ALIGN_TOP_LEFT, cfg->padding, top);
	lv_obj_add_style(s->field, &theme_style_card, 0);
	lv_obj_set_style_radius(s->field, 12, 0);
	lv_obj_set_style_border_width(s->field, 0, 0);
	lv_obj_set_style_shadow_width(s->field, 0, 0);
	lv_obj_set_style_pad_all(s->field, 14, 0);
	lv_obj_set_style_pad_right(s->field, 60, 0);
	lv_obj_set_style_text_font(s->field, &font_ui_24, 0);
	keyboard_style_caret(s->field);
	lv_obj_add_event_cb(s->field, search_changed_cb, LV_EVENT_VALUE_CHANGED, s);

	s->clear_btn = lv_btn_create(s->screen);
	lv_obj_set_size(s->clear_btn, 56, 56);
	lv_obj_align(s->clear_btn, LV_ALIGN_TOP_RIGHT, -cfg->padding - 4, top + (62 - 56) / 2);
	lv_obj_set_style_bg_opa(s->clear_btn, LV_OPA_TRANSP, 0);
	lv_obj_set_style_shadow_width(s->clear_btn, 0, 0);
	lv_obj_set_style_border_width(s->clear_btn, 0, 0);
	lv_obj_set_style_pad_all(s->clear_btn, 0, 0);
	lv_obj_set_hidden(s->clear_btn, true);
	lv_obj_add_event_cb(s->clear_btn, search_clear_cb, LV_EVENT_CLICKED, s);
	lv_obj_t *clear_icon = lv_image_create(s->clear_btn);
	lv_image_set_src(clear_icon, &icon_clear);
	lv_obj_add_style(clear_icon, &theme_style_icon, 0);
	lv_obj_set_style_image_opa(clear_icon, LV_OPA_70, 0);
	lv_obj_center(clear_icon);

	for (int i = 0; i < s->kind_count; i++) {
		lv_obj_t *pill = lv_btn_create(s->screen);
		lv_obj_set_size(pill, 140, 52);
		lv_obj_set_style_radius(pill, LV_RADIUS_CIRCLE, 0);
		lv_obj_set_style_shadow_width(pill, 0, 0);
		lv_obj_set_style_border_width(pill, 0, 0);
		lv_obj_align(pill, LV_ALIGN_TOP_LEFT, cfg->padding + i * 150, top + 78);
		lv_obj_add_event_cb(pill, search_pill_cb, LV_EVENT_CLICKED, s);
		lv_obj_t *label = lv_label_create(pill);
		lv_label_set_text(label, tr(kind_keys[i]));
		lv_obj_set_style_text_font(label, &font_ui_20, 0);
		lv_obj_center(label);
		s->pills[i] = pill;
	}
	search_paint(s);
	if (search_page_count == 1) {
		theme_register_refresh(search_paint_all);
	}

	s->keyboard = keyboard_create(s->screen, cfg->screen_width, 316, s->field, NULL, "ok", search_accept_cb, s);
	switcher_attach_back_gesture(s->screen);
	return s;
}
