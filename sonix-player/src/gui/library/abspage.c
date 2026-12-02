#include "abspage.h"

#include <malloc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/library/audiobooks.h"
#include "src/gui/nowplaying/cover.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/confirm.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/gui/streaming/msrvui.h"
#include "src/gui/streaming/netart.h"
#include "src/gui/wireless/wifisettings.h"
#include "src/system/core/lang.h"
#include "src/system/device/system.h"
#include "src/system/library/abssync.h"
#include "src/system/library/audiobookdb.h"
#include "src/system/net/wifi.h"
#include "src/system/streaming/abs.h"

#define PAGE_LIMIT 50
#define MAX_HELD (4 * PAGE_LIMIT)
#define ROW_THUMB 60
#define BOOK_COVER 240
#define LIST_SLOTS (NETART_SLOTS - 1) // the last slot is the book page's cover
#define BOOK_SLOT (NETART_SLOTS - 1)
#define HISTORY_DEPTH 8

lv_obj_t *abs_home_screen;
static lv_obj_t *list_screen;
static lv_obj_t *book_screen;
static lv_obj_t *settings_screen;
static lv_obj_t *library_screen;

static void show_error(const char *key) { toast_error(key ? key : "msrv_server_error"); }

static bool wifi_up(void) {
#ifdef HOST_BUILD
	return true;
#else
	wifi_status_t status;
	wifi_get_status(&status);
	return status.state == WIFI_STATE_CONNECTED && status.ip[0] != '\0';
#endif
}

static void duration_text(int seconds, char *out, size_t size) {
	if (seconds <= 0) {
		out[0] = '\0';
	} else if (seconds >= 3600) {
		snprintf(out, size, "%d h %02d min", seconds / 3600, seconds / 60 % 60);
	} else {
		snprintf(out, size, "%d min", (seconds + 59) / 60);
	}
}

// ---------------------------------------------------------------------------
// Covers: netart slots, one owner for the list and the book page
// ---------------------------------------------------------------------------

static const char art_owner;
static lv_timer_t *art_timer;
static int slot_row[NETART_SLOTS]; // list row, or -1; BOOK_SLOT: 0 while asked

static lv_obj_t *list_container;
static lv_obj_t *list_title;
static lv_obj_t *list_empty;
static lv_obj_t *row_thumbs[MAX_HELD];
static char row_cover[MAX_HELD][NETART_URL_MAX];
static cover_image_t row_images[MAX_HELD];
static bool row_has_image[MAX_HELD];
static bool row_art_done[MAX_HELD];

static lv_obj_t *book_cover;
static cover_image_t book_image;
static bool book_has_image;

static void show_image(lv_obj_t *img, cover_image_t *image) {
	lv_obj_remove_style(img, &theme_style_icon, 0);
	lv_obj_set_style_image_recolor_opa(img, LV_OPA_TRANSP, 0);
	lv_obj_set_style_radius(img, 6, 0);
	lv_obj_set_style_clip_corner(img, true, 0);
	lv_image_set_scale(img, LV_SCALE_NONE); // the placeholder glyph was drawn at half size
	lv_image_set_src(img, &image->dsc);
}

static void art_request_visible(void);

static void art_poll_cb(lv_timer_t *t) {
	bool any = false, freed = false;
	for (int slot = 0; slot < NETART_SLOTS; slot++) {
		int row = slot_row[slot];
		if (row < 0) {
			continue;
		}
		any = true;
		cover_image_t image;
		bool finished = false;
		if (!netart_take(&art_owner, slot, &image, &finished)) {
			if (finished) {
				if (slot != BOOK_SLOT && row < MAX_HELD) {
					row_art_done[row] = true;
				}
				slot_row[slot] = -1;
				freed = true;
			}
			continue;
		}
		if (slot == BOOK_SLOT) {
			cover_free(&book_image);
			book_image = image;
			book_has_image = true;
			show_image(book_cover, &book_image);
		} else if (row < MAX_HELD && row_thumbs[row]) {
			cover_free(&row_images[row]);
			row_images[row] = image;
			row_has_image[row] = true;
			row_art_done[row] = true;
			show_image(row_thumbs[row], &row_images[row]);
		} else {
			cover_free(&image);
		}
		slot_row[slot] = -1;
		freed = true;
	}
	if (freed) {
		art_request_visible();
	}
	if (!any) {
		lv_timer_pause(t);
	}
}

static void art_release_list(void) {
	for (int slot = 0; slot < LIST_SLOTS; slot++) {
		netart_release(&art_owner, slot);
		slot_row[slot] = -1;
	}
}

static void art_request_visible(void) {
	if (!list_container || lv_screen_active() != list_screen) {
		return;
	}
	int32_t top = lv_obj_get_scroll_y(list_container);
	int32_t height = lv_obj_get_height(list_container);
	uint32_t children = lv_obj_get_child_count(list_container);
	for (uint32_t c = 0; c < children && c < MAX_HELD; c++) {
		int row = (int)c;
		if (!row_thumbs[row] || row_art_done[row] || !row_cover[row][0]) {
			continue;
		}
		lv_obj_t *w = lv_obj_get_child(list_container, (int32_t)c);
		int32_t y = lv_obj_get_y(w);
		if (y + lv_obj_get_height(w) < top - height / 2 || y > top + height + height / 2) {
			continue;
		}
		int free_slot = -1;
		bool queued = false;
		for (int slot = 0; slot < LIST_SLOTS; slot++) {
			queued |= slot_row[slot] == row;
			if (free_slot < 0 && slot_row[slot] < 0) {
				free_slot = slot;
			}
		}
		if (queued) {
			continue;
		}
		if (free_slot < 0) {
			return;
		}
		slot_row[free_slot] = row;
		lv_timer_resume(art_timer);
		netart_request(&art_owner, free_slot, row_cover[row], ROW_THUMB);
	}
}

static void art_forget_rows(void) {
	art_release_list();
	for (int row = 0; row < MAX_HELD; row++) {
		row_thumbs[row] = NULL;
		row_cover[row][0] = '\0';
		row_has_image[row] = false;
		row_art_done[row] = false;
		cover_free(&row_images[row]);
	}
}

// ---------------------------------------------------------------------------
// The list
// ---------------------------------------------------------------------------

typedef struct {
	abs_list_t list;
	char arg[ABS_ID_MAX];
	char title[160];
} list_ref_t;

typedef struct {
	list_ref_t ref;
	int offset;
	unsigned gen;
	abs_item_t items[PAGE_LIMIT];
	int count;
	bool more;
	const char *error;
} list_job_t;

static abs_item_t held[MAX_HELD];
static int held_count;
static bool held_more;
static bool loading;
static unsigned list_gen;
static list_ref_t current;
static bool have_current;
static list_ref_t history[HISTORY_DEPTH];
static int history_len;

static void open_book(const abs_item_t *it);
static void run_list(const list_ref_t *ref, bool push_history);

static void row_clicked_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	int i = (int)(intptr_t)lv_event_get_user_data(e);
	if (i < 0 || i >= held_count) {
		return;
	}
	const abs_item_t *it = &held[i];
	list_ref_t ref = {0};
	snprintf(ref.arg, sizeof(ref.arg), "%s", it->id);
	snprintf(ref.title, sizeof(ref.title), "%s", it->title);
	switch (it->kind) {
	case ABS_ITEM_BOOK:
		open_book(it);
		return;
	case ABS_ITEM_SERIES:
		ref.list = ABS_L_SERIES_BOOKS;
		run_list(&ref, true);
		return;
	case ABS_ITEM_AUTHOR:
		ref.list = ABS_L_AUTHOR_BOOKS;
		run_list(&ref, true);
		return;
	}
}

static void make_row(const abs_item_t *it, int index) {
	lv_obj_t *row = lv_btn_create(list_container);
	lv_obj_set_size(row, lv_pct(100), 88);
	lv_obj_add_style(row, &theme_style_card, 0);
	lv_obj_add_style(row, &theme_style_card_pressed, LV_STATE_PRESSED);
	lv_obj_set_style_radius(row, 12, 0);
	lv_obj_set_style_border_width(row, 0, 0);
	lv_obj_set_style_shadow_width(row, 0, 0);
	lv_obj_set_style_pad_hor(row, 16, 0);
	lv_obj_set_style_pad_ver(row, 0, 0);
	lv_obj_set_style_pad_column(row, 12, 0);
	lv_obj_set_scrollable(row, false);
	lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_event_bubble(row, true);
	lv_obj_add_event_cb(row, row_clicked_cb, LV_EVENT_CLICKED, (void *)(intptr_t)index);

	char detail[200] = "";
	if (it->kind == ABS_ITEM_BOOK) {
		char length[32];
		duration_text(it->duration, length, sizeof(length));
		snprintf(detail, sizeof(detail), "%s%s%s", it->author, it->author[0] && length[0] ? " \xC2\xB7 " : "", length);
		char url[NETART_URL_MAX];
		if (abs_cover_url(it->id, ROW_THUMB, url, sizeof(url))) {
			lv_obj_t *thumb = lv_image_create(row);
			lv_obj_set_size(thumb, ROW_THUMB, ROW_THUMB);
			lv_image_set_inner_align(thumb, LV_IMAGE_ALIGN_CENTER);
			lv_image_set_src(thumb, &icon_book_headphones);
			lv_image_set_scale(thumb, 128);
			lv_obj_add_style(thumb, &theme_style_icon, 0);
			lv_obj_set_style_image_recolor_opa(thumb, LV_OPA_COVER, 0);
			lv_obj_set_event_bubble(thumb, true);
			row_thumbs[index] = thumb;
			snprintf(row_cover[index], sizeof(row_cover[0]), "%s", url);
		}
	} else if (it->count > 0) {
		snprintf(detail, sizeof(detail), tr("abs_books_count"), it->count);
	}

	lv_obj_t *texts = lv_obj_create(row);
	lv_obj_set_flex_grow(texts, 1);
	lv_obj_set_height(texts, LV_SIZE_CONTENT);
	lv_obj_set_style_bg_opa(texts, 0, 0);
	lv_obj_set_style_border_width(texts, 0, 0);
	lv_obj_set_style_pad_all(texts, 0, 0);
	lv_obj_set_style_pad_row(texts, 6, 0);
	lv_obj_set_scrollable(texts, false);
	lv_obj_set_event_bubble(texts, true);
	lv_obj_set_flex_flow(texts, LV_FLEX_FLOW_COLUMN);

	lv_obj_t *label = lv_label_create(texts);
	lv_label_set_text(label, it->title);
	lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
	lv_obj_set_width(label, lv_pct(100));
	lv_obj_set_height(label, lv_font_get_line_height(&font_ui_22));
	lv_obj_add_style(label, &theme_style_text, 0);
	lv_obj_set_style_text_font(label, &font_ui_22, 0);

	if (detail[0]) {
		lv_obj_t *sub = lv_label_create(texts);
		lv_label_set_text(sub, detail);
		lv_label_set_long_mode(sub, LV_LABEL_LONG_DOT);
		lv_obj_set_width(sub, lv_pct(100));
		lv_obj_set_height(sub, lv_font_get_line_height(&font_ui_18));
		lv_obj_add_style(sub, &theme_style_text_dim, 0);
		lv_obj_set_style_text_font(sub, &font_ui_18, 0);
	}
}

static bool list_work(void *arg) {
	list_job_t *job = arg;
	bool ok = abs_list(job->ref.list, job->ref.arg, job->offset, PAGE_LIMIT, job->items, &job->count, &job->more);
	if (!ok) {
		job->error = abs_last_error();
	}
	return ok;
}

static void list_done(bool ok, void *arg) {
	list_job_t *job = arg;
	if (job->gen != list_gen) {
		free(job); // a newer list was asked for meanwhile
		return;
	}
	loading = false;
	if (!ok) {
		show_error(job->error);
		free(job);
		return;
	}
	if (job->offset == 0) {
		art_forget_rows();
		lv_obj_clean(list_container);
		held_count = 0;
		lv_label_set_text(list_title, job->ref.title);
	}
	for (int i = 0; i < job->count && held_count < MAX_HELD; i++) {
		held[held_count] = job->items[i];
		make_row(&held[held_count], held_count);
		held_count++;
	}
	held_more = job->more && held_count < MAX_HELD;
	lv_obj_set_hidden(list_empty, held_count != 0);
	if (lv_screen_active() != list_screen && job->offset == 0) {
		switch_screen(list_screen);
	}
	lv_obj_update_layout(list_container);
	art_request_visible();
	free(job);
}

static void submit(const list_ref_t *ref, int offset) {
	list_job_t *job = calloc(1, sizeof(*job));
	if (!job) {
		return;
	}
	job->ref = *ref;
	job->offset = offset;
	job->gen = ++list_gen;
	loading = true;
	msrvui_run(offset == 0 ? "loading" : NULL, list_work, list_done, job);
}

static void run_list(const list_ref_t *ref, bool push_history) {
	if (push_history && have_current && lv_screen_active() == list_screen && history_len < HISTORY_DEPTH) {
		history[history_len++] = current;
	} else if (lv_screen_active() != list_screen) {
		history_len = 0;
	}
	current = *ref;
	have_current = true;
	held_more = false;
	submit(ref, 0);
}

static void maybe_load_more(void) {
	if (loading || !held_more || !have_current || lv_screen_active() != list_screen) {
		return;
	}
	if (lv_obj_get_scroll_bottom(list_container) > lv_obj_get_height(list_container)) {
		return;
	}
	submit(&current, held_count);
}

static void list_scrolled_cb(lv_event_t *e) {
	(void)e;
	art_request_visible();
	maybe_load_more();
}

static bool list_back_peek(void) { return history_len > 0; }

static bool list_back_guard(void) {
	if (history_len == 0) {
		have_current = false;
		return false;
	}
	current = history[--history_len];
	held_more = false;
	submit(&current, 0);
	return true;
}

static void list_loaded_cb(lv_event_t *e) {
	(void)e;
	lv_obj_update_layout(list_container);
	art_request_visible();
}

// ---------------------------------------------------------------------------
// The book page
// ---------------------------------------------------------------------------

static abs_book_t book;
static bool have_book;
static lv_obj_t *book_title;
static lv_obj_t *book_author;
static lv_obj_t *book_facts;
static lv_obj_t *book_state;
static lv_obj_t *book_bar;
static lv_obj_t *download_row;
static lv_obj_t *cancel_row;
static lv_obj_t *play_row;
static lv_obj_t *delete_row;
static lv_obj_t *finished_row;
static lv_obj_t *unfinished_row;
static lv_obj_t *book_summary;
static lv_timer_t *book_timer;
static bool book_downloaded;

// The book in the audiobook index, from the copy's first file.
static bool local_book(char *out, size_t size) {
	char dir[1000];
	if (!have_book || !abs_local_dir(book.id, book.author, book.title, dir, sizeof(dir))) {
		return false;
	}
	abs_marker_t m;
	if (!abs_marker_read(dir, &m)) {
		return false;
	}
	char first[1200];
	snprintf(first, sizeof(first), "%s/%s", dir, m.names[0]);
	abs_marker_free(&m);
	return audiobookdb_book_for_file(first, out, size);
}

static void book_refresh(void) {
	if (!have_book) {
		return;
	}
	abs_dl_status_t st;
	abs_download_status(&st);
	bool mine = strcmp(st.id, book.id) == 0;
	bool running = mine && st.state == ABS_DL_RUNNING;
	if (mine && (st.state == ABS_DL_DONE || st.state == ABS_DL_FAILED)) {
		if (st.state == ABS_DL_FAILED) {
			show_error(st.error);
		}
		abs_download_acknowledge();
	}
	if (mine && st.state == ABS_DL_CANCELLED) {
		abs_download_acknowledge();
	}
	book_downloaded = !running && abs_is_downloaded(book.id, book.author, book.title);

	char text[200];
	if (running) {
		int pct = st.total > 0 ? (int)(st.done * 100 / st.total) : 0;
		snprintf(text, sizeof(text), tr("abs_downloading_file"), st.file, st.files, pct);
		lv_bar_set_value(book_bar, pct * 10, LV_ANIM_OFF);
	} else if (book_downloaded) {
		snprintf(text, sizeof(text), "%s", tr("abs_on_card"));
	} else if (book.finished) {
		snprintf(text, sizeof(text), "%s", tr("audiobook_finished"));
	} else if (book.has_progress && book.duration > 0) {
		snprintf(text, sizeof(text), tr("abs_listened"), (int)(book.progress_time * 100 / book.duration));
	} else {
		text[0] = '\0';
	}
	if (book_downloaded && (book.finished || book.has_progress)) {
		size_t n = strlen(text);
		if (book.finished) {
			snprintf(text + n, sizeof(text) - n, " \xC2\xB7 %s", tr("audiobook_finished"));
		} else if (book.duration > 0) {
			char pct[64];
			snprintf(pct, sizeof(pct), tr("abs_listened"), (int)(book.progress_time * 100 / book.duration));
			snprintf(text + n, sizeof(text) - n, " \xC2\xB7 %s", pct);
		}
	}
	lv_label_set_text(book_state, text);
	lv_obj_set_hidden(book_state, !text[0]);
	lv_obj_set_hidden(book_bar, !running);
	lv_obj_set_hidden(download_row, running || book_downloaded);
	lv_obj_set_hidden(cancel_row, !running);
	lv_obj_set_hidden(play_row, !book_downloaded);
	lv_obj_set_hidden(delete_row, !book_downloaded);
	lv_obj_set_hidden(finished_row, book.finished);
	lv_obj_set_hidden(unfinished_row, !book.finished && !book.has_progress);
	if (running) {
		lv_timer_resume(book_timer);
	}
}

static void book_timer_cb(lv_timer_t *t) {
	if (lv_screen_active() != book_screen || !abs_download_busy()) {
		lv_timer_pause(t);
	}
	if (lv_screen_active() == book_screen) {
		book_refresh();
	}
}

static void book_fill(void) {
	lv_label_set_text(book_title, book.title);
	lv_label_set_text(book_author, book.author);
	char facts[400], length[32];
	duration_text((int)book.duration, length, sizeof(length));
	snprintf(facts, sizeof(facts), "%s", length);
	if (book.narrator[0]) {
		size_t n = strlen(facts);
		snprintf(facts + n, sizeof(facts) - n, "%s", facts[0] ? " \xC2\xB7 " : "");
		n = strlen(facts);
		snprintf(facts + n, sizeof(facts) - n, tr("abs_read_by"), book.narrator);
	}
	if (book.series[0]) {
		size_t n = strlen(facts);
		snprintf(facts + n, sizeof(facts) - n, "\n%s", book.series);
	}
	lv_label_set_text(book_facts, facts);
	lv_label_set_text(book_summary, book.description ? book.description : "");

	netart_release(&art_owner, BOOK_SLOT);
	cover_free(&book_image);
	book_has_image = false;
	lv_image_set_src(book_cover, &icon_book_headphones);
	lv_obj_add_style(book_cover, &theme_style_icon, 0);
	lv_obj_set_style_image_recolor_opa(book_cover, LV_OPA_COVER, 0);
	char url[NETART_URL_MAX];
	if (abs_cover_url(book.id, BOOK_COVER, url, sizeof(url))) {
		slot_row[BOOK_SLOT] = 0;
		lv_timer_resume(art_timer);
		netart_request(&art_owner, BOOK_SLOT, url, BOOK_COVER);
	}
	book_refresh();
}

typedef struct {
	char id[ABS_ID_MAX];
	abs_book_t b;
	const char *error;
} book_job_t;

static bool book_work(void *arg) {
	book_job_t *job = arg;
	bool ok = abs_book_get(job->id, &job->b);
	if (!ok) {
		job->error = abs_last_error();
	}
	return ok;
}

static void book_done(bool ok, void *arg) {
	book_job_t *job = arg;
	if (!ok) {
		abs_book_free(&job->b);
		show_error(job->error);
		free(job);
		return;
	}
	if (have_book) {
		abs_book_free(&book);
	}
	book = job->b;
	have_book = true;
	free(job);
	book_fill();
	switch_screen(book_screen);
	lv_obj_scroll_to_y(lv_obj_get_parent(book_title), 0, LV_ANIM_OFF);
}

static void open_book(const abs_item_t *it) {
	book_job_t *job = calloc(1, sizeof(*job));
	if (!job) {
		return;
	}
	snprintf(job->id, sizeof(job->id), "%s", it->id);
	msrvui_run("loading", book_work, book_done, job);
}

static void download_cb(lv_event_t *e) {
	(void)e;
	if (!have_book) {
		return;
	}
	if (abs_download_busy()) {
		toast_error("abs_another_download");
		return;
	}
	if (!gui_card_available()) {
		toast_error("no_card_to_scan");
		return;
	}
	if (!abs_download_start(&book)) {
		toast_error("msrv_server_error");
		return;
	}
	book_refresh();
}

static void cancel_cb(lv_event_t *e) {
	(void)e;
	abs_download_cancel();
}

static void play_cb(lv_event_t *e) {
	(void)e;
	char path[512];
	if (!local_book(path, sizeof(path))) {
		// On the card but not in the index (a scan was running): a scan finds it.
		toast_error("abs_not_indexed");
		return;
	}
	audiobooks_open_book(path);
}

static bool delete_work(void *arg) {
	(void)arg;
	return abs_delete_local(book.id, book.author, book.title);
}

static void delete_done(bool ok, void *arg) {
	(void)arg;
	if (!ok) {
		toast_error("abs_delete_failed");
	}
	book_refresh();
}

static void do_delete(void *user) {
	(void)user;
	msrvui_run(NULL, delete_work, delete_done, NULL);
}

static void delete_cb(lv_event_t *e) {
	(void)e;
	confirm_show(tr("abs_delete_download_q"), tr("abs_delete_note"), tr("delete"), do_delete, NULL);
}

static void mark(bool finished) {
	if (!have_book) {
		return;
	}
	char path[512];
	bool local = book_downloaded && local_book(path, sizeof(path));
	abssync_mark(book.id, local ? path : NULL, book.duration, finished);
	book.finished = finished;
	book.has_progress = finished;
	book.progress_time = finished ? book.duration : 0;
	book_refresh();
}

static void finished_cb(lv_event_t *e) {
	(void)e;
	mark(true);
}

static void unfinished_cb(lv_event_t *e) {
	(void)e;
	mark(false);
}

static void book_loaded_cb(lv_event_t *e) {
	(void)e;
	book_refresh();
}

static lv_obj_t *text_label(lv_obj_t *parent, const lv_font_t *font, bool dim) {
	lv_obj_t *l = lv_label_create(parent);
	lv_obj_set_width(l, lv_pct(100));
	lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
	lv_obj_add_style(l, dim ? &theme_style_text_dim : &theme_style_text, 0);
	lv_obj_set_style_text_font(l, font, 0);
	lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
	return l;
}

static void build_book_page(gui_config_t *cfg) {
	book_screen = lv_obj_create(NULL);
	lv_obj_t *c = settingsrow_page(book_screen, cfg, "abs_audiobookshelf");

	book_cover = lv_image_create(c);
	lv_obj_set_size(book_cover, BOOK_COVER, BOOK_COVER);
	lv_image_set_inner_align(book_cover, LV_IMAGE_ALIGN_CENTER);
	lv_image_set_src(book_cover, &icon_book_headphones);
	lv_obj_add_style(book_cover, &theme_style_icon, 0);

	book_title = text_label(c, &font_ui_26, false);
	book_author = text_label(c, &font_ui_22, false);
	book_facts = text_label(c, &font_ui_18, true);
	book_state = text_label(c, &font_ui_20, false);

	book_bar = lv_bar_create(c);
	lv_obj_set_size(book_bar, lv_pct(100), 12);
	lv_bar_set_range(book_bar, 0, 1000);
	lv_obj_set_style_bg_color(book_bar, theme()->surface_pressed, LV_PART_MAIN);
	lv_obj_set_style_bg_opa(book_bar, LV_OPA_COVER, LV_PART_MAIN);
	lv_obj_set_style_bg_color(book_bar, theme()->accent, LV_PART_INDICATOR);
	lv_obj_set_style_radius(book_bar, LV_RADIUS_CIRCLE, LV_PART_MAIN);
	lv_obj_set_style_radius(book_bar, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);

	play_row = settingsrow_action(c, "abs_play", play_cb, NULL);
	download_row = settingsrow_action(c, "abs_download", download_cb, NULL);
	cancel_row = settingsrow_action(c, "abs_cancel_download", cancel_cb, NULL);
	finished_row = settingsrow_action(c, "abs_mark_finished", finished_cb, NULL);
	unfinished_row = settingsrow_action(c, "abs_mark_unfinished", unfinished_cb, NULL);
	delete_row = settingsrow_action(c, "abs_delete_download", delete_cb, NULL);

	book_summary = text_label(c, &font_ui_20, true);
	lv_obj_set_style_text_align(book_summary, LV_TEXT_ALIGN_LEFT, 0);
	lv_obj_set_style_pad_top(book_summary, 8, 0);

	book_timer = lv_timer_create(book_timer_cb, 500, NULL);
	lv_timer_pause(book_timer);
	lv_obj_add_event_cb(book_screen, book_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	switcher_attach_back_gesture(book_screen);
	player_sheet_attach_drag(book_screen, true);
}

// ---------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------

static lv_obj_t *server_value;
static lv_obj_t *tailnet_value;
static lv_obj_t *signin_row;
static lv_obj_t *library_row;
static lv_obj_t *library_value;
static lv_obj_t *signout_row;
static lv_obj_t *signout_value;

static void rebuild_home(void);

static void settings_refresh(void) {
	abs_info_t info;
	abs_info(&info);
	lv_label_set_text(server_value, info.server[0] ? info.server : tr("not_set"));
	lv_label_set_text(tailnet_value, info.tailnet[0] ? info.tailnet : tr("not_set"));
	lv_obj_set_hidden(signin_row, !info.server[0] || info.signed_in);
	lv_obj_set_hidden(library_row, !info.signed_in);
	lv_obj_set_hidden(signout_row, !info.signed_in);
	lv_label_set_text(signout_value, info.user);
	lv_label_set_text(library_value, info.library_name[0] ? info.library_name : tr("not_set"));
	settingsrow_chevron_active(library_row, info.several_libraries);
}

static void changed(void) {
	settings_refresh();
	rebuild_home();
}

static bool probe_work(void *arg) {
	(void)arg;
	return abs_probe();
}

static void probe_done(bool ok, void *arg) {
	(void)arg;
	if (ok) {
		toast_success("abs_found_server");
	} else {
		show_error("msrv_unreachable");
	}
	settings_refresh();
}

static void server_accepted(const char *text) {
	abs_set_server(text);
	changed();
	if (text[0]) {
		msrvui_run("jellyfin_checking_server", probe_work, probe_done, NULL);
	}
}

static void tailnet_accepted(const char *text) {
	abs_set_tailnet(text);
	settings_refresh();
}

static void server_row_cb(lv_event_t *e) {
	(void)e;
	abs_info_t info;
	abs_info(&info);
	msrvui_entry_open("jellyfin_server", "abs_server_note", info.server, settings_screen, server_accepted);
}

static void tailnet_row_cb(lv_event_t *e) {
	(void)e;
	abs_info_t info;
	abs_info(&info);
	msrvui_entry_open("jellyfin_away_address", "abs_away_note", info.tailnet, settings_screen, tailnet_accepted);
}

typedef struct {
	char user[96];
	char password[160];
	const char *error;
} login_job_t;

static bool login_work(void *arg) {
	login_job_t *job = arg;
	bool ok = abs_login(job->user, job->password);
	memset(job->password, 0, sizeof(job->password));
	if (!ok) {
		job->error = abs_last_error();
	}
	return ok;
}

static void login_done(bool ok, void *arg) {
	login_job_t *job = arg;
	if (ok) {
		switch_screen(settings_screen);
		toast_success("signed_in");
	} else {
		show_error(job->error ? job->error : "msrv_sign_in_failed");
	}
	free(job);
	changed();
}

static void login_accepted(const char *user, const char *password) {
	login_job_t *job = calloc(1, sizeof(*job));
	if (!job) {
		return;
	}
	snprintf(job->user, sizeof(job->user), "%s", user);
	snprintf(job->password, sizeof(job->password), "%s", password);
	msrvui_run("jellyfin_signing_in", login_work, login_done, job);
}

static void signin_row_cb(lv_event_t *e) {
	(void)e;
	msrvui_login_open("jellyfin_sign_in_password", login_accepted);
}

static bool logout_work(void *arg) {
	(void)arg;
	abs_logout();
	return true;
}

static void logout_done(bool ok, void *arg) {
	(void)ok;
	(void)arg;
	toast_success("signed_out");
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

// The library, picked only when the account has more than one.
static lv_obj_t *libs_list;
static abs_library_t libraries[ABS_MAX_LIBRARIES];
static int library_count;

static bool libraries_work(void *arg) {
	(void)arg;
	library_count = abs_libraries(libraries, ABS_MAX_LIBRARIES);
	return library_count > 0;
}

static void library_pick_cb(lv_event_t *e) {
	int i = (int)(intptr_t)lv_event_get_user_data(e);
	if (i >= 0 && i < library_count) {
		abs_set_library(libraries[i].id, libraries[i].name);
		switch_screen(settings_screen);
		changed();
	}
}

static void libraries_done(bool ok, void *arg) {
	(void)arg;
	if (!ok) {
		show_error(abs_last_error());
		return;
	}
	lv_obj_clean(libs_list);
	for (int i = 0; i < library_count; i++) {
		lv_obj_t *row = settingsrow_add(libs_list, "jellyfin_library", NULL, library_pick_cb, (void *)(intptr_t)i);
		lv_label_set_text(settingsrow_name_label(row), libraries[i].name);
	}
	switch_screen(library_screen);
}

static void libs_row_cb(lv_event_t *e) {
	(void)e;
	abs_info_t info;
	abs_info(&info);
	if (info.several_libraries) {
		msrvui_run("loading", libraries_work, libraries_done, NULL);
	}
}

static void settings_loaded_cb(lv_event_t *e) {
	(void)e;
	settings_refresh();
}

static void build_settings_page(gui_config_t *cfg) {
	settings_screen = lv_obj_create(NULL);
	lv_obj_t *c = settingsrow_page(settings_screen, cfg, "abs_settings");
	settingsrow_add(c, "jellyfin_server", &server_value, server_row_cb, NULL);
	settingsrow_add(c, "jellyfin_away_address", &tailnet_value, tailnet_row_cb, NULL);
	signin_row = settingsrow_add(c, "jellyfin_sign_in_password", NULL, signin_row_cb, NULL);
	library_row = settingsrow_add(c, "jellyfin_library", &library_value, libs_row_cb, NULL);
	signout_row = settingsrow_add(c, "jellyfin_sign_out", &signout_value, signout_row_cb, NULL);
	lv_obj_add_event_cb(settings_screen, settings_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	switcher_attach_back_gesture(settings_screen);

	library_screen = lv_obj_create(NULL);
	libs_list = settingsrow_page(library_screen, cfg, "jellyfin_library");
	switcher_attach_back_gesture(library_screen);
	settings_refresh();
}

// ---------------------------------------------------------------------------
// Home
// ---------------------------------------------------------------------------

static lv_obj_t *home_container;

typedef struct {
	const char *key;
	abs_list_t list;
} home_row_t;

static const home_row_t HOME_ROWS[] = {
	{"abs_continue_listening", ABS_L_CONTINUE},
	{"audiobook_library", ABS_L_LIBRARY},
	{"audiobook_series", ABS_L_SERIES},
	{"audiobook_authors", ABS_L_AUTHORS},
};

static void home_row_cb(lv_event_t *e) {
	const home_row_t *row = lv_event_get_user_data(e);
	list_ref_t ref = {0};
	ref.list = row->list;
	snprintf(ref.title, sizeof(ref.title), "%s", tr(row->key));
	run_list(&ref, false);
}

static void open_settings_cb(lv_event_t *e) {
	(void)e;
	switch_screen(settings_screen);
}

// Search: the books, series or authors whose name holds the text.
static msrvui_search_t *search_page;

static void search_accept(int kind, const char *text) {
	static const abs_list_t KINDS[] = {ABS_L_SEARCH_BOOKS, ABS_L_SEARCH_SERIES, ABS_L_SEARCH_AUTHORS};
	list_ref_t ref = {0};
	ref.list = KINDS[kind % 3];
	snprintf(ref.arg, sizeof(ref.arg), "%s", text);
	snprintf(ref.title, sizeof(ref.title), "%s", text);
	run_list(&ref, false);
}

static void open_search_cb(lv_event_t *e) {
	(void)e;
	msrvui_search_open(search_page);
}

static void open_wifi_cb(lv_event_t *e) {
	(void)e;
	switch_screen(wifisettings_screen);
}

static lv_obj_t *home_note(const char *key) {
	lv_obj_t *note = lv_label_create(home_container);
	lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(note, lv_pct(100));
	lv_obj_add_style(note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(note, &font_ui_20, 0);
	lv_label_set_text(note, tr(key));
	return note;
}

static void rebuild_home(void) {
	if (!home_container) {
		return;
	}
	lv_obj_clean(home_container);
	if (!abs_ready()) {
		home_note("abs_not_set_up");
		lv_obj_t *row = settingsrow_add(home_container, "settings", NULL, open_settings_cb, NULL);
		lv_obj_set_style_margin_top(row, 16, 0);
		return;
	}
	if (!wifi_up()) {
		home_note("enable_wi_fi_first");
		lv_obj_t *row = settingsrow_add(home_container, "wi_fi_settings", NULL, open_wifi_cb, NULL);
		lv_obj_set_style_margin_top(row, 16, 0);
		return;
	}
	for (size_t i = 0; i < sizeof(HOME_ROWS) / sizeof(HOME_ROWS[0]); i++) {
		settingsrow_add(home_container, HOME_ROWS[i].key, NULL, home_row_cb, (void *)&HOME_ROWS[i]);
	}
}

static void home_loaded_cb(lv_event_t *e) {
	(void)e;
	netart_set_root(storage_sd_root());
	rebuild_home();
}

void abspage_open(void) {
	rebuild_home();
	switch_screen(abs_home_screen);
}

static lv_obj_t *corner_button(lv_obj_t *screen, gui_config_t *cfg, int slot, const lv_image_dsc_t *glyph,
							   lv_event_cb_t cb) {
	lv_obj_t *button = lv_btn_create(screen);
	lv_obj_set_size(button, 56, 56);
	lv_obj_set_style_bg_opa(button, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(button, 0, 0);
	lv_obj_set_style_shadow_width(button, 0, 0);
	lv_obj_set_style_pad_all(button, 0, 0);
	lv_obj_align(button, LV_ALIGN_TOP_RIGHT, -cfg->padding - slot * (56 + 6), cfg->padding + cfg->top_bar_height);
	lv_obj_t *icon = lv_image_create(button);
	lv_image_set_src(icon, glyph);
	lv_obj_add_style(icon, &theme_style_icon, 0);
	lv_obj_center(icon);
	lv_obj_add_event_cb(button, cb, LV_EVENT_CLICKED, NULL);
	return button;
}

void abspage_init(gui_config_t *cfg) {
	msrvui_init(cfg);
	for (int i = 0; i < NETART_SLOTS; i++) {
		slot_row[i] = -1;
	}

	abs_home_screen = lv_obj_create(NULL);
	home_container = settingsrow_page(abs_home_screen, cfg, "abs_audiobookshelf");
	settingsrow_title_corner_slots(settingsrow_page_title(abs_home_screen), cfg, 2);
	corner_button(abs_home_screen, cfg, 0, &icon_music_settings, open_settings_cb);
	corner_button(abs_home_screen, cfg, 1, &icon_search, open_search_cb);
	static const char *const SEARCH_KINDS[] = {"books", "audiobook_series", "audiobook_authors"};
	search_page = msrvui_search_create(cfg, "abs_search_hint", SEARCH_KINDS, 3, search_accept);
	lv_obj_add_event_cb(abs_home_screen, home_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	switcher_attach_back_gesture(abs_home_screen);
	player_sheet_attach_drag(abs_home_screen, true);

	list_screen = lv_obj_create(NULL);
	list_container = settingsrow_page(list_screen, cfg, "abs_audiobookshelf");
	list_title = settingsrow_page_title(list_screen);
	list_empty = lv_label_create(list_screen);
	lv_label_set_text(list_empty, tr("no_results"));
	lv_obj_add_style(list_empty, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(list_empty, &font_ui_24, 0);
	lv_obj_align(list_empty, LV_ALIGN_TOP_MID, 0, settingsrow_content_top(cfg) + 100);
	lv_obj_set_hidden(list_empty, true);
	lv_obj_add_event_cb(list_container, list_scrolled_cb, LV_EVENT_SCROLL, NULL);
	lv_obj_add_event_cb(list_screen, list_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	switcher_attach_back_gesture(list_screen);
	switcher_set_back_guard(list_screen, list_back_guard);
	switcher_set_back_guard_peek(list_screen, list_back_peek);
	player_sheet_attach_drag(list_screen, true);
	player_sheet_attach_drag(list_container, true);

	build_book_page(cfg);
	build_settings_page(cfg);

	art_timer = lv_timer_create(art_poll_cb, 120, NULL);
	lv_timer_pause(art_timer);
}
