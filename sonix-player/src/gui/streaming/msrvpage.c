#include "msrvpage.h"

#include <malloc.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/keyboard.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/spinner.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/streaming/qobuzart.h"
#include "src/gui/wireless/wifisettings.h"
#include "src/system/core/lang.h"
#include "src/system/core/utils.h"
#include "src/system/decode/growfile.h"
#include "src/system/device/system.h"
#include "src/system/net/wifi.h"
#include "src/system/net/wifitransfer.h"
#include "src/system/playback/device_state.h"
#include "src/system/playback/playlist.h"
#include "src/system/streaming/jellyfin.h"
#include "src/system/streaming/plex.h"
#include "src/system/streaming/msrvcache.h"
#include "src/system/streaming/streamturn.h"

// ---------------------------------------------------------------------------
// Media-server front end: a port of qobuzpage.c driven by an msrv_ops_t.
//
// Same shape: one worker with a one-job slot for everything that blocks
// (lists, starting playback), results back through gui_post(); a prefetch
// thread of its own; a queue watchdog once a second on the GUI thread. See
// qobuzpage.c for the long reasoning behind each piece; the comments here only
// say what differs.
//
// Two pointers to the server, never confused:
//   * `current`: the server being BROWSED (home, search, new lists);
//   * the tag in a queued track's cache path: the server it PLAYS from. The
//     queue, the prefetch and the prepare callback go by that alone, so
//     browsing Plex while a Jellyfin queue plays does not disturb it.
// ---------------------------------------------------------------------------

#define PAGE_LIMIT 50
#define MAX_HELD (4 * PAGE_LIMIT)
#define URL_MAX 1024
#define TAG_MAX 16

// Every server this page knows, by tag. A queue outlives browsing, so the
// prefetch looks its server up here rather than trusting `current`.
static const msrv_ops_t *const SOURCES[] = {
	&jellyfin_ops,
	&plex_ops,
};

// A constant-bitrate MP3 transcode's size, for servers that stream it without
// a length (see msrvcache_start).
static long expected_bytes(const msrv_ops_t *ops, const msrv_item_t *track, const char *ext) {
	int kbps = ops->transcode_kbps ? ops->transcode_kbps() : 0;
	if (kbps <= 0 || track->duration <= 0 || strcmp(ext, "mp3") != 0) {
		return 0;
	}
	return (long)track->duration * kbps * 125L;
}

static const msrv_ops_t *ops_for_tag(const char *tag) {
	for (size_t i = 0; i < sizeof(SOURCES) / sizeof(SOURCES[0]); i++) {
		if (tag && strcmp(SOURCES[i]->tag, tag) == 0) {
			return SOURCES[i];
		}
	}
	return NULL;
}

lv_obj_t *msrv_home_screen;
lv_obj_t *msrv_list_screen;
#define list_screen msrv_list_screen
static lv_obj_t *search_screen;

static const msrv_ops_t *current;
static void (*open_settings_fn)(void);

// ---------------------------------------------------------------------------
// the worker
// ---------------------------------------------------------------------------

typedef enum {
	JOB_NONE = 0,
	JOB_LIST,
	JOB_PLAY,
} job_kind_t;

typedef struct {
	job_kind_t kind;
	const msrv_ops_t *ops; // the server the job is for
	msrv_list_t list;	   // JOB_LIST
	char arg[256];		   // the list's argument: an id or a search query
	char title[160];	   // what the list page is called
	int index;			   // JOB_PLAY: which row playback starts from
	int offset;			   // first entry of this page: 0 = new list
} job_t;

static pthread_mutex_t job_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t job_ready = PTHREAD_COND_INITIALIZER;
static job_t pending;
static bool have_pending;
static bool worker_started;

// What came back. Written by the worker only, read by the GUI in job_done_cb.
static msrv_item_t result_items[MAX_HELD];
static int result_count;
static int result_from;
static bool result_more;
static job_kind_t result_kind;
static msrv_list_t result_list;
static const msrv_ops_t *result_ops;
static char result_error[256];
static char result_title[160];

// What the list on screen is, so a row tap knows what to do and with whom.
static msrv_list_t list_kind;
static const msrv_ops_t *list_ops;

static bool page_more;
static bool page_loading;

static void submit(const job_t *job) {
	pthread_mutex_lock(&job_lock);
	pending = *job;
	have_pending = true;
	pthread_cond_signal(&job_ready);
	pthread_mutex_unlock(&job_lock);
}

// The language key of why `ops` failed, translated, into result_error. Read on
// the worker: last_error() is per thread.
static void set_error(const msrv_ops_t *ops, const char *fallback) {
	const char *key = ops && ops->last_error ? ops->last_error() : NULL;
	snprintf(result_error, sizeof(result_error), "%s", tr(key && key[0] ? key : fallback));
}

// ---------------------------------------------------------------------------
// the busy veil (lists only; playback starts while downloading)
// ---------------------------------------------------------------------------

static lv_obj_t *busy_layer;

static void busy_hide(void) {
	if (busy_layer) {
		lv_obj_set_hidden(busy_layer, true);
	}
}

static void busy_show(void) {
	if (!busy_layer) {
		return;
	}
	lv_obj_set_hidden(busy_layer, false);
	lv_obj_move_foreground(busy_layer);
}

static void build_busy_layer(void) {
	busy_layer = lv_obj_create(lv_layer_sys());
	lv_obj_set_size(busy_layer, lv_pct(100), lv_pct(100));
	lv_obj_set_pos(busy_layer, 0, 0);
	lv_obj_set_style_bg_color(busy_layer, lv_color_black(), 0);
	lv_obj_set_style_bg_opa(busy_layer, LV_OPA_50, 0);
	lv_obj_set_style_border_width(busy_layer, 0, 0);
	lv_obj_set_style_radius(busy_layer, 0, 0);
	lv_obj_set_scrollable(busy_layer, false);
	lv_obj_set_hidden(busy_layer, true);
	lv_obj_set_flex_flow(busy_layer, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(busy_layer, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

	lv_obj_t *spin = spinner_create(busy_layer, &icon_loader_big);
	lv_obj_set_style_image_recolor(spin, lv_color_white(), 0);
	lv_obj_set_style_image_recolor_opa(spin, LV_OPA_COVER, 0);
}

// ---------------------------------------------------------------------------
// the result list
// ---------------------------------------------------------------------------

static lv_obj_t *list_container;
static lv_obj_t *list_title;
static lv_obj_t *list_empty;

static void rebuild_home(void);
static void row_clicked_cb(lv_event_t *e);

static void duration_text(int seconds, char *out, size_t size) {
	if (seconds <= 0) {
		out[0] = '\0';
		return;
	}
	snprintf(out, size, "%d:%02d", seconds / 60, seconds % 60);
}

static bool list_is_tracks(msrv_list_t kind) {
	switch (kind) {
	case MSRV_L_ALBUM_TRACKS:
	case MSRV_L_PLAYLIST_TRACKS:
	case MSRV_L_FAV_TRACKS:
	case MSRV_L_MOST_PLAYED:
	case MSRV_L_SEARCH_TRACKS:
		return true;
	default:
		return false;
	}
}

// ---------------------------------------------------------------------------
// ROW MENU: not yet. Favourites and playlist edits come later; when they do,
// the per-row ellipsis goes in make_row() (see qobuzpage.c row_menu_cb /
// row_menu_kind) and its actions run through msrv_ops_t calls on the worker.
// ---------------------------------------------------------------------------

#define ROW_THUMB 60

// Row cover art: twelve qobuzart slots shared by the visible rows (see
// qobuzpage.c).
static lv_obj_t *row_thumbs[MAX_HELD];
static char row_cover_url[MAX_HELD][QOBUZART_URL_MAX];
static cover_image_t row_images[MAX_HELD];
static bool row_has_image[MAX_HELD];
static bool row_art_failed[MAX_HELD];

static const char msrv_art_owner;
static int slot_owner[QOBUZART_SLOTS];
static lv_timer_t *art_timer;

static bool art_any_pending(void) {
	for (int i = 0; i < QOBUZART_SLOTS; i++) {
		if (slot_owner[i] >= 0) {
			return true;
		}
	}
	return false;
}

static void art_wake(void) {
	if (art_timer) {
		lv_timer_resume(art_timer);
	}
}

static void art_release_slot(int slot) {
	if (slot < 0 || slot >= QOBUZART_SLOTS) {
		return;
	}
	qobuzart_release(&msrv_art_owner, slot);
	slot_owner[slot] = -1;
}

static void art_request_visible(void);

static void art_poll_cb(lv_timer_t *timer) {
	bool freed = false;
	if (!art_any_pending()) {
		lv_timer_pause(timer);
		return;
	}

	for (int slot = 0; slot < QOBUZART_SLOTS; slot++) {
		int row = slot_owner[slot];
		if (row < 0 || row >= MAX_HELD || !row_thumbs[row]) {
			continue;
		}
		cover_image_t image;
		bool finished = false;
		if (!qobuzart_take(&msrv_art_owner, slot, &image, &finished)) {
			if (finished) {
				row_art_failed[row] = true;
				freed = true;
				slot_owner[slot] = -1;
			}
			continue;
		}

		cover_free(&row_images[row]);
		row_images[row] = image;
		row_has_image[row] = true;
		lv_obj_remove_style(row_thumbs[row], &theme_style_icon, 0);
		lv_obj_set_style_image_recolor_opa(row_thumbs[row], LV_OPA_TRANSP, 0);
		lv_obj_set_style_radius(row_thumbs[row], 6, 0);
		lv_obj_set_style_clip_corner(row_thumbs[row], true, 0);
		lv_image_set_src(row_thumbs[row], &row_images[row].dsc);

		slot_owner[slot] = -1;
		freed = true;
	}

	if (freed) {
		art_request_visible();
	}
}

static void art_request_visible(void) {
	if (!list_container) {
		return;
	}

	int32_t view_top = lv_obj_get_scroll_y(list_container);
	int32_t view_height = lv_obj_get_height(list_container);
	int32_t margin = view_height / 2;

	uint32_t children = lv_obj_get_child_count(list_container);
	for (uint32_t c = 0; c < children && c < MAX_HELD; c++) {
		int row = (int)c;
		if (!row_thumbs[row] || row_has_image[row] || row_art_failed[row] || !row_cover_url[row][0]) {
			continue;
		}

		lv_obj_t *widget = lv_obj_get_child(list_container, (int32_t)c);
		int32_t y = lv_obj_get_y(widget);
		int32_t h = lv_obj_get_height(widget);
		if (y + h < view_top - margin || y > view_top + view_height + margin) {
			continue;
		}

		bool queued = false;
		for (int slot = 0; slot < QOBUZART_SLOTS && !queued; slot++) {
			queued = slot_owner[slot] == row;
		}
		if (queued) {
			continue;
		}

		int free_slot = -1;
		for (int slot = 0; slot < QOBUZART_SLOTS && free_slot < 0; slot++) {
			if (slot_owner[slot] < 0) {
				free_slot = slot;
			}
		}
		if (free_slot < 0) {
			return;
		}

		slot_owner[free_slot] = row;
		art_wake();
		qobuzart_request(&msrv_art_owner, free_slot, row_cover_url[row], ROW_THUMB);
	}
}

static void maybe_load_more(void);

static void list_scrolled_cb(lv_event_t *e) {
	(void)e;
	art_request_visible();
	maybe_load_more();
}

// Before lv_obj_clean(): forget the rows the thumbnail pass writes to.
static void art_forget_rows(void) {
	for (int slot = 0; slot < QOBUZART_SLOTS; slot++) {
		art_release_slot(slot);
	}
	for (int row = 0; row < MAX_HELD; row++) {
		row_thumbs[row] = NULL;
		row_cover_url[row][0] = '\0';
		row_has_image[row] = false;
		row_art_failed[row] = false;
		cover_free(&row_images[row]);
	}
}

// Gives the decoded thumbnails back while keeping the rows (see qobuzpage.c).
static void art_drop_pictures(void) {
	for (int slot = 0; slot < QOBUZART_SLOTS; slot++) {
		art_release_slot(slot);
	}
	for (int row = 0; row < MAX_HELD; row++) {
		if (row_thumbs[row] && row_has_image[row]) {
			lv_image_set_src(row_thumbs[row], &icon_music2);
			lv_obj_add_style(row_thumbs[row], &theme_style_icon, 0);
			lv_obj_set_style_image_recolor_opa(row_thumbs[row], LV_OPA_COVER, 0);
			lv_obj_set_style_clip_corner(row_thumbs[row], false, 0);
			lv_obj_set_style_radius(row_thumbs[row], 0, 0);
		}
		row_has_image[row] = false;
		cover_free(&row_images[row]);
	}
}

#define ART_DROP_DELAY_MS 20000
static lv_timer_t *art_drop_timer;

static void art_drop_cb(lv_timer_t *timer) {
	lv_timer_pause(timer);
	art_drop_pictures();
	malloc_trim(0);
}

static void list_loaded_cb(lv_event_t *e) {
	(void)e;
	if (art_drop_timer) {
		lv_timer_pause(art_drop_timer);
	}
	if (!list_container) {
		return;
	}
	art_wake();
	lv_obj_update_layout(list_container);
	art_request_visible();
}

static void list_unloaded_cb(lv_event_t *e) {
	(void)e;
	if (art_drop_timer) {
		lv_timer_reset(art_drop_timer);
		lv_timer_resume(art_drop_timer);
	}
}

static lv_obj_t *make_row(const char *name, const char *detail, const char *cover_url, int index) {
	lv_obj_t *row = lv_btn_create(list_container);
	lv_obj_set_size(row, lv_pct(100), 88);
	lv_obj_add_style(row, &theme_style_card, 0);
	lv_obj_add_style(row, &theme_style_card_pressed, LV_STATE_PRESSED);
	lv_obj_set_style_radius(row, 12, 0);
	lv_obj_set_style_border_width(row, 0, 0);
	lv_obj_set_style_shadow_width(row, 0, 0);
	lv_obj_set_style_pad_hor(row, 16, 0);
	lv_obj_set_style_pad_ver(row, 0, 0);
	lv_obj_set_style_pad_column(row, 8, 0);
	lv_obj_set_scrollable(row, false);
	lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_event_bubble(row, true);
	lv_obj_add_event_cb(row, row_clicked_cb, LV_EVENT_CLICKED, (void *)(intptr_t)index);

	if (cover_url && cover_url[0] && index < MAX_HELD) {
		lv_obj_t *thumb = lv_image_create(row);
		lv_obj_set_size(thumb, ROW_THUMB, ROW_THUMB);
		lv_image_set_inner_align(thumb, LV_IMAGE_ALIGN_CENTER);
		lv_image_set_src(thumb, &icon_music2);
		lv_obj_add_style(thumb, &theme_style_icon, 0);
		lv_obj_set_style_image_recolor_opa(thumb, LV_OPA_COVER, 0);
		lv_obj_set_event_bubble(thumb, true);
		row_thumbs[index] = thumb;
		snprintf(row_cover_url[index], sizeof(row_cover_url[0]), "%s", cover_url);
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
	lv_obj_set_flex_align(texts, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

	lv_obj_t *label = lv_label_create(texts);
	lv_label_set_text(label, name);
	lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
	lv_obj_set_width(label, lv_pct(100));
	lv_obj_set_height(label, lv_font_get_line_height(&font_ui_22));
	lv_obj_add_style(label, &theme_style_text, 0);
	lv_obj_set_style_text_font(label, &font_ui_22, 0);

	if (detail && detail[0]) {
		lv_obj_t *sub = lv_label_create(texts);
		lv_label_set_text(sub, detail);
		lv_label_set_long_mode(sub, LV_LABEL_LONG_DOT);
		lv_obj_set_width(sub, lv_pct(100));
		lv_obj_set_height(sub, lv_font_get_line_height(&font_ui_18));
		lv_obj_add_style(sub, &theme_style_text_dim, 0);
		lv_obj_set_style_text_font(sub, &font_ui_18, 0);
	}

	// ROW MENU goes here (see the note above).

	return row;
}

// `from` > 0 appends the next page without touching the rows already there.
static void fill_list(int from) {
	if (from == 0) {
		art_forget_rows();
		lv_obj_clean(list_container);
	}
	list_kind = result_list;
	list_ops = result_ops;

	for (int i = from; i < result_count; i++) {
		const msrv_item_t *it = &result_items[i];
		char detail[400];
		char cover[QOBUZART_URL_MAX];
		if (!it->cover[0] || !list_ops->cover_url(it->cover, ROW_THUMB, cover, sizeof(cover))) {
			cover[0] = '\0';
		}

		switch (it->kind) {
		case MSRV_ITEM_TRACK: {
			char length[16];
			duration_text(it->duration, length, sizeof(length));
			snprintf(detail, sizeof(detail), "%s%s%s", it->artist, it->artist[0] && length[0] ? " \xC2\xB7 " : "",
					 length);
			break;
		}
		case MSRV_ITEM_ALBUM:
			if (it->year > 0) {
				snprintf(detail, sizeof(detail), "%s%s%d", it->artist, it->artist[0] ? " \xC2\xB7 " : "", it->year);
			} else {
				snprintf(detail, sizeof(detail), "%s", it->artist);
			}
			break;
		case MSRV_ITEM_PLAYLIST:
			snprintf(detail, sizeof(detail), tr("playlist_tracks"), it->number);
			break;
		default:
			detail[0] = '\0';
			break;
		}
		make_row(it->title, detail, cover, i);
	}

	lv_obj_update_layout(list_container);
	art_request_visible();

	lv_obj_set_hidden(list_empty, result_count != 0);
	lv_label_set_text(list_title, result_title);
}

// ---------------------------------------------------------------------------
// what comes back from the worker, on the GUI thread
// ---------------------------------------------------------------------------

static void job_done_cb(void *user) {
	(void)user;
	busy_hide();

	if (result_error[0]) {
		gui_notify_popup(result_error);
		page_loading = false;
		return;
	}

	if (result_kind == JOB_PLAY) {
		return; // the worker already opened the player when the music started
	}

	fill_list(result_from);
	page_loading = false;
	page_more = result_more && result_count < MAX_HELD;
	if (lv_screen_active() != list_screen && result_from == 0) {
		switch_screen(list_screen);
	}
}

// ---------------------------------------------------------------------------
// playback
// ---------------------------------------------------------------------------

#define PREFETCH_AHEAD 2

static void slow_start_async(void *user) {
	int seconds = (int)(intptr_t)user;
	char message[128];
	snprintf(message, sizeof(message), tr("stream_slow_connection"), seconds);
	gui_notify_popup(message);
}

static void on_slow_start(int seconds) { gui_post(slow_start_async, (void *)(intptr_t)seconds); }

static bool waiting_for_track;

// The queue: one server's list at a time (a new tap replaces it). The tag is
// copied, not the ops pointer, so the queue is found from the cache path.
static msrv_item_t queued_tracks[MAX_HELD];
static int queued_count;
static char queued_tag[TAG_MAX];

static bool track_is_playable(const char *path);
static void prefetch_urgent(const char *wanted_path);

static void resume_if_waiting_async(void *user) {
	(void)user;
	if (!waiting_for_track || wifitransfer_get_enabled()) {
		return;
	}
	int index = playlist_current_index();
	char path[512];
	if (index < 0 || !playlist_path_at(index, path, sizeof(path))) {
		return;
	}
	if (msrvcache_owns(path) && !track_is_playable(path)) {
		fprintf(stderr, "msrv: something arrived but the queue is waiting for '%s', which is not ready\n", path);
		return;
	}
	waiting_for_track = false;
	fprintf(stderr, "msrv: restarting the queue from slot %d ('%s')\n", index, path);
	device_state_play_queue_index(index);
	player_refresh_now_playing();
}

// Fully downloaded (under any extension), or downloading right now.
static bool track_is_playable(const char *path) {
	char tag[TAG_MAX], id[MSRV_ID_MAX];
	if (!msrvcache_track_of(path, tag, sizeof(tag), id, sizeof(id))) {
		return false;
	}
	if (msrvcache_find(tag, id, NULL, 0)) {
		return true;
	}
	char dtag[TAG_MAX], did[MSRV_ID_MAX];
	bool downloading = msrvcache_downloading(dtag, sizeof(dtag), did, sizeof(did)) && strcmp(dtag, tag) == 0 &&
					   strcmp(did, id) == 0;
	bool growing = growfile_is_growing(path);
	if (growing != downloading) {
		fprintf(stderr, "msrv: '%s' -- growfile says %d, the cache says %d: THEY DISAGREE\n", path, growing,
				downloading);
	}
	return growing || downloading;
}

static void downloading_note_async(void *user) {
	(void)user;
	gui_notify_popup("downloading");
}

// May run on any thread (device_state calls it from the worker too): no LVGL.
static bool msrv_prepare_track(const char *path) {
	if (!msrvcache_owns(path)) {
		waiting_for_track = false;
		return true;
	}
	if (track_is_playable(path)) {
		waiting_for_track = false;
		return true;
	}
	fprintf(stderr, "msrv: '%s' not ready: stopping and requesting it\n", path);
	msrvcache_set_network_wanted(true);
	waiting_for_track = true;
	device_state_stop();
	prefetch_urgent(path);
	gui_post(downloading_note_async, NULL);
	return false;
}

static void cover_ready_async(void *user) {
	char *path = user;
	device_state_t state;
	device_state_get(&state);
	if (path && strcmp(path, state.current_file) == 0) {
		player_refresh_now_playing();
	}
	free(path);
}

static void play_started_async(void *user) {
	(void)user;
	player_refresh_now_playing();
	switch_screen(player_screen);
}

// The extension of a cache path ("flac" from ".../id.flac").
static const char *path_ext(const char *path) {
	const char *dot = strrchr(path, '.');
	return dot ? dot + 1 : "";
}

// The 500 px cover address for the sidecar, or NULL.
static const char *sidecar_cover(const msrv_ops_t *ops, const msrv_item_t *t, char *buf, size_t size) {
	return t->cover[0] && ops->cover_url(t->cover, 500, buf, size) ? buf : NULL;
}

// ---------------------------------------------------------------------------
// prefetching, on a thread of its own
// ---------------------------------------------------------------------------

static pthread_mutex_t prefetch_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t prefetch_ready = PTHREAD_COND_INITIALIZER;

// The track to download now, by tag and id. Empty id = nothing to do.
static char want_tag[TAG_MAX];
static char want_id[MSRV_ID_MAX];
static bool prefetch_started;

static char failed_tag[TAG_MAX];
static char failed_id[MSRV_ID_MAX];
static uint32_t failed_ms;
#define PREFETCH_RETRY_MS 4000

static void *prefetch_main(void *arg);

// Under prefetch_lock.
static void set_want(const char *tag, const char *id) {
	snprintf(want_tag, sizeof(want_tag), "%s", tag ? tag : "");
	snprintf(want_id, sizeof(want_id), "%s", id ? id : "");
	pthread_cond_broadcast(&prefetch_ready);
}

static bool want_is(const char *tag, const char *id) { return strcmp(want_tag, tag) == 0 && strcmp(want_id, id) == 0; }

static void prefetch_start(void) {
	pthread_mutex_lock(&prefetch_lock);
	if (!prefetch_started) {
		pthread_t thread;
		if (pthread_create(&thread, NULL, prefetch_main, NULL) == 0) {
			pthread_detach(thread);
			prefetch_started = true;
		}
	}
	pthread_cond_broadcast(&prefetch_ready);
	pthread_mutex_unlock(&prefetch_lock);
}

// The track needed NOW. Abandons any other download first, never the wanted
// one (see qobuzpage.c prefetch_urgent).
static void prefetch_urgent(const char *wanted_path) {
	char tag[TAG_MAX], id[MSRV_ID_MAX];
	if (!wanted_path || !msrvcache_track_of(wanted_path, tag, sizeof(tag), id, sizeof(id))) {
		return;
	}

	char stem[512];
	snprintf(stem, sizeof(stem), "%s", wanted_path);
	char *dot = strrchr(stem, '.');
	if (dot) {
		*(dot + 1) = '\0';
	}
	char dtag[TAG_MAX], did[MSRV_ID_MAX];
	bool already_ours = growfile_prefix_is_growing(stem) ||
						(msrvcache_downloading(dtag, sizeof(dtag), did, sizeof(did)) && strcmp(dtag, tag) == 0 &&
						 strcmp(did, id) == 0);
	if (!already_ours) {
		streamturn_abandon_all();
	} else {
		fprintf(stderr, "msrv: %s/%s is already downloading, not dropping it\n", tag, id);
	}

	msrvcache_set_network_wanted(true);

	pthread_mutex_lock(&prefetch_lock);
	set_want(tag, id);
	pthread_mutex_unlock(&prefetch_lock);
}

// Downloads one queued track with its sidecars. Prefetch thread.
static bool prepare_track(const msrv_ops_t *ops, const msrv_item_t *track, char *path, size_t size) {
	char url[URL_MAX];
	char ext[16];
	if (!ops->stream_url(track, url, sizeof(url), ext, sizeof(ext))) {
		return false;
	}

	// The request may have moved on while the address was being fetched.
	pthread_mutex_lock(&prefetch_lock);
	bool superseded = want_id[0] && !want_is(ops->tag, track->id);
	pthread_mutex_unlock(&prefetch_lock);
	if (superseded) {
		fprintf(stderr, "msrv: %s/%s no longer needed, not even starting it\n", ops->tag, track->id);
		return false;
	}

	if (!msrvcache_start(ops->tag, track->id, url, ext, track->duration, expected_bytes(ops, track, ext), path, size)) {
		return false;
	}

	char expected[16];
	char guessed[512];
	ops->expected_ext(track, expected, sizeof(expected));
	msrvcache_path(ops->tag, track->id, expected, guessed, sizeof(guessed));
	if (strcmp(guessed, path) != 0) {
		fprintf(stderr, "msrv: WARNING real name '%s' but the queue expects '%s'\n", path, guessed);
	}

	char cover[URL_MAX];
	msrvcache_write_sidecars(ops->tag, track->id, ext, track->title, track->artist, track->album, track->album_id,
							 track->number, sidecar_cover(ops, track, cover, sizeof(cover)));
	msrvcache_note_played(path);

	char *owned = strdup(path);
	if (owned) {
		gui_post(cover_ready_async, owned);
	}
	return true;
}

// Worker: starts the tapped track and queues the whole list behind it.
static void do_play(const msrv_ops_t *ops, int index) {
	if (!ops || index < 0 || index >= result_count || result_items[index].kind != MSRV_ITEM_TRACK) {
		return;
	}
	const msrv_item_t *track = &result_items[index];

	streamturn_abandon_all();

	char url[URL_MAX];
	char ext[16];
	if (!ops->stream_url(track, url, sizeof(url), ext, sizeof(ext))) {
		set_error(ops, "download_failed");
		return;
	}

	char path[512];
	if (!msrvcache_start(ops->tag, track->id, url, ext, track->duration, expected_bytes(ops, track, ext), path, sizeof(path))) {
		const char *why = msrvcache_last_error();
		snprintf(result_error, sizeof(result_error), "%s", why && why[0] ? why : tr("download_failed"));
		return;
	}

	msrvcache_note_played(path);
	// Tags before playback starts: that is when device_state reads them.
	msrvcache_write_sidecars(ops->tag, track->id, ext, track->title, track->artist, track->album, track->album_id,
							 track->number, NULL);

	// The whole list, each under the name it has or will have.
	static char paths[MAX_HELD][512];
	static const char *path_ptr[MAX_HELD];

	queued_count = 0;
	snprintf(queued_tag, sizeof(queued_tag), "%s", ops->tag);
	int start = 0;
	for (int i = 0; i < result_count && queued_count < MAX_HELD; i++) {
		const msrv_item_t *t = &result_items[i];
		if (t->kind != MSRV_ITEM_TRACK) {
			continue;
		}
		char *p = paths[queued_count];
		if (i == index) {
			start = queued_count;
			snprintf(p, sizeof(paths[0]), "%s", path);
		} else if (!msrvcache_find(ops->tag, t->id, p, sizeof(paths[0]))) {
			char expected[16];
			ops->expected_ext(t, expected, sizeof(expected));
			msrvcache_path(ops->tag, t->id, expected, p, sizeof(paths[0]));
		}
		if (!p[0]) {
			continue; // an id the cache refuses: it cannot be queued
		}
		path_ptr[queued_count] = p;
		queued_tracks[queued_count] = *t;
		queued_count++;
	}

	if (queued_count == 0) {
		return;
	}

	// Tags for the rest now, so the Queue page shows titles, not ids.
	for (int i = 0; i < queued_count; i++) {
		if (i == start) {
			continue;
		}
		const msrv_item_t *t = &queued_tracks[i];
		msrvcache_write_sidecars(ops->tag, t->id, path_ext(paths[i]), t->title, t->artist, t->album, t->album_id,
								 t->number, NULL);
	}

	device_state_play_list(path_ptr, queued_count, start);

	char cover[URL_MAX];
	msrvcache_write_sidecars(ops->tag, track->id, ext, track->title, track->artist, track->album, track->album_id,
							 track->number, sidecar_cover(ops, track, cover, sizeof(cover)));

	gui_post(play_started_async, NULL);
	prefetch_start();
}

// The queue watchdog, once a second on the GUI thread: protects the queued
// files from the sweep and tells the prefetch thread the first missing track
// between the current one and PREFETCH_AHEAD after it.
static void queue_watch_cb(lv_timer_t *timer) {
	(void)timer;
	bool library_queue = playlist_is_library_backed();
	if (library_queue) {
		msrvcache_set_protected(NULL, 0);
		waiting_for_track = false;
	}

	bool transfer_on = wifitransfer_get_enabled();
	if (transfer_on) {
		waiting_for_track = false;
	}

	int count = playlist_count();
	int current_index = playlist_current_index();

	static char queued[MSRVCACHE_PROTECTED_MAX][512];
	static const char *queued_ptr[MSRVCACHE_PROTECTED_MAX];
	int protect = 0;
	for (int i = current_index; !library_queue && i >= 0 && i < count && protect < MSRVCACHE_PROTECTED_MAX; i++) {
		if (playlist_path_at(i, queued[protect], sizeof(queued[0]))) {
			queued_ptr[protect] = queued[protect];
			protect++;
		}
	}
	if (!library_queue) {
		msrvcache_set_protected(queued_ptr, protect);
	}

	char tag[TAG_MAX] = "", id[MSRV_ID_MAX] = "";
	if (!library_queue && !transfer_on && current_index >= 0 && queued_count > 0) {
		for (int i = current_index; i <= current_index + PREFETCH_AHEAD && i < count && !id[0]; i++) {
			char path[512];
			if (!playlist_path_at(i, path, sizeof(path)) || !msrvcache_owns(path)) {
				continue;
			}
			char t[TAG_MAX], d[MSRV_ID_MAX];
			if (msrvcache_track_of(path, t, sizeof(t), d, sizeof(d)) && !msrvcache_find(t, d, NULL, 0)) {
				snprintf(tag, sizeof(tag), "%s", t);
				snprintf(id, sizeof(id), "%s", d);
			}
		}
	}

	pthread_mutex_lock(&prefetch_lock);
	if (!want_is(tag, id)) {
		set_want(tag, id);
	}
	pthread_mutex_unlock(&prefetch_lock);

	if (waiting_for_track) {
		int index = playlist_current_index();
		char wanted[512];
		if (index >= 0 && playlist_path_at(index, wanted, sizeof(wanted)) && !msrvcache_owns(wanted)) {
			waiting_for_track = false;
		}
	}

	msrvcache_set_network_wanted(id[0] != '\0' || waiting_for_track);
}

static void *prefetch_main(void *arg) {
	(void)arg;
	thread_be_background("msrv prefetch");

	for (;;) {
		pthread_mutex_lock(&prefetch_lock);
		while (!want_id[0]) {
			pthread_cond_wait(&prefetch_ready, &prefetch_lock);
		}
		char tag[TAG_MAX], id[MSRV_ID_MAX];
		snprintf(tag, sizeof(tag), "%s", want_tag);
		snprintf(id, sizeof(id), "%s", want_id);
		pthread_mutex_unlock(&prefetch_lock);

		if (strcmp(id, failed_id) == 0 && strcmp(tag, failed_tag) == 0 &&
			lv_tick_get() - failed_ms < PREFETCH_RETRY_MS) {
			usleep(300 * 1000);
			continue;
		}

		// From the track's own tag to its server and its queued data.
		const msrv_ops_t *ops = ops_for_tag(tag);
		int index = -1;
		if (ops && strcmp(tag, queued_tag) == 0) {
			for (int i = 0; i < queued_count && index < 0; i++) {
				if (strcmp(queued_tracks[i].id, id) == 0) {
					index = i;
				}
			}
		}

		if (index < 0) {
			fprintf(stderr, "msrv: %s/%s is not in the list we know, not downloading it\n", tag, id);
			snprintf(failed_tag, sizeof(failed_tag), "%s", tag);
			snprintf(failed_id, sizeof(failed_id), "%s", id);
			failed_ms = lv_tick_get();
			pthread_mutex_lock(&prefetch_lock);
			if (want_is(tag, id)) {
				set_want("", "");
			}
			pthread_mutex_unlock(&prefetch_lock);
			continue;
		}

		msrv_item_t track = queued_tracks[index];
		msrvcache_wait_idle();

		pthread_mutex_lock(&prefetch_lock);
		bool moved_on = !want_is(tag, id);
		pthread_mutex_unlock(&prefetch_lock);
		if (moved_on) {
			continue;
		}

		char next_path[512];
		bool ok = prepare_track(ops, &track, next_path, sizeof(next_path));
		if (!ok) {
			fprintf(stderr, "msrv: %s/%s does not download: %s\n", tag, id, msrvcache_last_error());
			snprintf(failed_tag, sizeof(failed_tag), "%s", tag);
			snprintf(failed_id, sizeof(failed_id), "%s", id);
			failed_ms = lv_tick_get();
		} else if (strcmp(failed_id, id) == 0) {
			failed_id[0] = '\0';
		}

		pthread_mutex_lock(&prefetch_lock);
		if (want_is(tag, id)) {
			set_want("", "");
		}
		bool superseded = want_id[0] && !want_is(tag, id);
		pthread_mutex_unlock(&prefetch_lock);

		char dtag[TAG_MAX], did[MSRV_ID_MAX];
		if (ok && superseded && msrvcache_downloading(dtag, sizeof(dtag), did, sizeof(did)) &&
			strcmp(dtag, tag) == 0 && strcmp(did, id) == 0) {
			fprintf(stderr, "msrv: %s/%s had started but is no longer needed, dropping it\n", tag, id);
			msrvcache_abandon_all(); // only ours: another service may be playing
		}

		if (ok && !superseded) {
			gui_post(resume_if_waiting_async, NULL);
		}
	}
	return NULL;
}

// ---------------------------------------------------------------------------
// the worker thread
// ---------------------------------------------------------------------------

static void *worker_main(void *arg) {
	(void)arg;

	for (;;) {
		pthread_mutex_lock(&job_lock);
		while (!have_pending) {
			pthread_cond_wait(&job_ready, &job_lock);
		}
		job_t job = pending;
		have_pending = false;
		pthread_mutex_unlock(&job_lock);

		result_error[0] = '\0';
		result_kind = job.kind;

		if (job.kind == JOB_PLAY) {
			do_play(job.ops, job.index);
			gui_post(job_done_cb, NULL);
			continue;
		}
		if (job.kind != JOB_LIST || !job.ops) {
			continue;
		}

		int off = job.offset;
		if (off < 0 || off >= MAX_HELD) {
			off = 0;
		}
		int want = MAX_HELD - off;
		if (want > PAGE_LIMIT) {
			want = PAGE_LIMIT;
		}
		if (off == 0) {
			result_count = 0;
		}

		result_list = job.list;
		result_ops = job.ops;
		snprintf(result_title, sizeof(result_title), "%s", job.title);

		int n = 0;
		bool more = false;
		if (!job.ops->list(job.list, job.arg, off, want, result_items + off, &n, &more)) {
			set_error(job.ops, "msrv_server_error");
			n = 0;
			more = false;
		}
		if (n < 0) {
			n = 0;
		} else if (n > want) {
			n = want;
		}
		result_from = off;
		result_count = off + n;
		result_more = more;

		gui_post(job_done_cb, NULL);
	}
	return NULL;
}

static void start_worker(void) {
	if (worker_started) {
		return;
	}
	pthread_t thread;
	if (pthread_create(&thread, NULL, worker_main, NULL) == 0) {
		pthread_detach(thread);
		worker_started = true;
	}
}

// ---------------------------------------------------------------------------
// going back: the list page keeps its own history (see qobuzpage.c)
// ---------------------------------------------------------------------------

#define LIST_HISTORY_DEPTH 8
static job_t list_history[LIST_HISTORY_DEPTH];
static int list_history_len;
static job_t current_list_job;
static bool have_current_list;

static bool list_back_has_step(void) { return list_history_len > 0; }

static bool list_back_guard(void) {
	if (list_history_len == 0) {
		have_current_list = false;
		return false;
	}
	job_t previous = list_history[--list_history_len];
	previous.offset = 0;
	have_current_list = true;
	current_list_job = previous;
	page_more = false;
	page_loading = false;
	start_worker();
	busy_show();
	submit(&previous);
	return true;
}

static void run(const job_t *job) {
	if (job->kind == JOB_LIST) {
		bool same = have_current_list && current_list_job.ops == job->ops && current_list_job.list == job->list &&
					strcmp(current_list_job.arg, job->arg) == 0;
		if (have_current_list && !same && lv_screen_active() == list_screen && list_history_len < LIST_HISTORY_DEPTH) {
			list_history[list_history_len++] = current_list_job;
		} else if (lv_screen_active() != list_screen) {
			list_history_len = 0;
		}
		current_list_job = *job;
		have_current_list = true;
		page_more = false;
		page_loading = false;
		busy_show();
	}
	start_worker();
	submit(job);
}

static void run_list(const msrv_ops_t *ops, msrv_list_t kind, const char *arg, const char *title) {
	job_t job = {0};
	job.kind = JOB_LIST;
	job.ops = ops;
	job.list = kind;
	snprintf(job.arg, sizeof(job.arg), "%s", arg ? arg : "");
	snprintf(job.title, sizeof(job.title), "%s", title ? title : "");
	run(&job);
}

static void maybe_load_more(void) {
	if (page_loading || !page_more) {
		return;
	}
	if (lv_screen_active() != list_screen || !have_current_list) {
		return;
	}
	if (player_sheet_drag_active() || switcher_back_drag_active()) {
		return;
	}
	if (lv_obj_get_scroll_bottom(list_container) > lv_obj_get_height(list_container)) {
		return;
	}
	page_loading = true;
	job_t job = current_list_job;
	job.offset = result_count;
	start_worker();
	submit(&job);
}

// ---------------------------------------------------------------------------
// taps
// ---------------------------------------------------------------------------

static void row_clicked_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	if (index < 0 || index >= result_count || !list_ops) {
		return;
	}
	const msrv_item_t *it = &result_items[index];

	switch (it->kind) {
	case MSRV_ITEM_TRACK: {
		if (!list_is_tracks(list_kind)) {
			return;
		}
		job_t job = {0};
		job.kind = JOB_PLAY;
		job.ops = list_ops;
		job.index = index;
		run(&job);
		return;
	}
	case MSRV_ITEM_ALBUM:
		run_list(list_ops, MSRV_L_ALBUM_TRACKS, it->id, it->title);
		return;
	case MSRV_ITEM_ARTIST:
		run_list(list_ops, MSRV_L_ARTIST_ALBUMS, it->id, it->title);
		return;
	case MSRV_ITEM_PLAYLIST:
		run_list(list_ops, MSRV_L_PLAYLIST_TRACKS, it->id, it->title);
		return;
	}
}

// ---------------------------------------------------------------------------
// search
// ---------------------------------------------------------------------------

static lv_obj_t *search_field;
static lv_obj_t *search_clear_btn;
static keyboard_t *search_keyboard;
static int search_kind_index; // 0 tracks, 1 albums, 2 artists
static lv_obj_t *search_pills[3];

static void paint_search_pills(void) {
	for (int i = 0; i < 3; i++) {
		bool on = i == search_kind_index;
		lv_obj_set_style_bg_color(search_pills[i], on ? theme()->accent : theme()->surface_pressed, 0);
		lv_obj_set_style_text_color(lv_obj_get_child(search_pills[i], 0), on ? lv_color_white() : theme()->text_primary,
									0);
	}
}

static void search_pill_cb(lv_event_t *e) {
	search_kind_index = (int)(intptr_t)lv_event_get_user_data(e);
	paint_search_pills();
}

static void refresh_search_clear(void) {
	if (!search_clear_btn) {
		return;
	}
	const char *text = lv_textarea_get_text(search_field);
	lv_obj_set_hidden(search_clear_btn, !(text && text[0]));
}

static void search_field_changed_cb(lv_event_t *e) {
	(void)e;
	refresh_search_clear();
}

static void search_clear_cb(lv_event_t *e) {
	(void)e;
	lv_textarea_set_text(search_field, "");
	keyboard_reset(search_keyboard);
	lv_obj_add_state(search_field, LV_STATE_FOCUSED);
	lv_obj_send_event(search_field, LV_EVENT_FOCUSED, NULL);
	refresh_search_clear();
}

static void search_accept_cb(lv_event_t *e) {
	(void)e;
	const char *text = lv_textarea_get_text(search_field);
	if (!text || !*text || !current) {
		return;
	}
	static const msrv_list_t KINDS[] = {MSRV_L_SEARCH_TRACKS, MSRV_L_SEARCH_ALBUMS, MSRV_L_SEARCH_ARTISTS};
	run_list(current, KINDS[search_kind_index], text, text);
}

static void open_search_cb(lv_event_t *e) {
	(void)e;
	lv_textarea_set_text(search_field, "");
	keyboard_reset(search_keyboard);
	lv_obj_add_state(search_field, LV_STATE_FOCUSED);
	lv_obj_send_event(search_field, LV_EVENT_FOCUSED, NULL);
	refresh_search_clear();
	switch_screen(search_screen);
}

static void build_search_page(gui_config_t *cfg) {
	search_screen = lv_obj_create(NULL);
	lv_obj_add_style(search_screen, &theme_style_screen, 0);

	settingsrow_title(search_screen, cfg, "search_2");
	int top = settingsrow_content_top(cfg);

	search_field = lv_textarea_create(search_screen);
	lv_textarea_set_one_line(search_field, true);
	lv_textarea_set_placeholder_text(search_field, tr("artist_album_or_track"));
	lv_obj_set_size(search_field, cfg->screen_width - 2 * cfg->padding, 62);
	lv_obj_set_scrollbar_mode(search_field, LV_SCROLLBAR_MODE_OFF);
	lv_obj_align(search_field, LV_ALIGN_TOP_LEFT, cfg->padding, top);
	lv_obj_add_style(search_field, &theme_style_card, 0);
	lv_obj_set_style_radius(search_field, 12, 0);
	lv_obj_set_style_border_width(search_field, 0, 0);
	lv_obj_set_style_shadow_width(search_field, 0, 0);
	lv_obj_set_style_pad_all(search_field, 14, 0);
	lv_obj_set_style_text_font(search_field, &font_ui_24, 0);
	keyboard_style_caret(search_field);
	lv_obj_add_event_cb(search_field, search_field_changed_cb, LV_EVENT_VALUE_CHANGED, NULL);

	search_clear_btn = lv_btn_create(search_screen);
	lv_obj_set_size(search_clear_btn, 56, 56);
	lv_obj_align(search_clear_btn, LV_ALIGN_TOP_RIGHT, -cfg->padding - 4, top + (62 - 56) / 2);
	lv_obj_set_style_bg_opa(search_clear_btn, LV_OPA_TRANSP, 0);
	lv_obj_set_style_shadow_width(search_clear_btn, 0, 0);
	lv_obj_set_style_border_width(search_clear_btn, 0, 0);
	lv_obj_set_style_pad_all(search_clear_btn, 0, 0);
	lv_obj_set_hidden(search_clear_btn, true);
	lv_obj_add_event_cb(search_clear_btn, search_clear_cb, LV_EVENT_CLICKED, NULL);

	lv_obj_t *search_clear_icon = lv_image_create(search_clear_btn);
	lv_image_set_src(search_clear_icon, &icon_clear);
	lv_obj_add_style(search_clear_icon, &theme_style_icon, 0);
	lv_obj_set_style_image_opa(search_clear_icon, LV_OPA_70, 0);
	lv_obj_center(search_clear_icon);

	lv_obj_set_style_pad_right(search_field, 60, 0);

	static const char *const KINDS[] = {"search_tracks_2", "albums", "artists"};
	for (int i = 0; i < 3; i++) {
		lv_obj_t *pill = lv_btn_create(search_screen);
		lv_obj_set_size(pill, 140, 52);
		lv_obj_set_style_radius(pill, LV_RADIUS_CIRCLE, 0);
		lv_obj_set_style_shadow_width(pill, 0, 0);
		lv_obj_set_style_border_width(pill, 0, 0);
		lv_obj_align(pill, LV_ALIGN_TOP_LEFT, cfg->padding + i * 150, top + 78);
		lv_obj_add_event_cb(pill, search_pill_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

		lv_obj_t *label = lv_label_create(pill);
		lv_label_set_text(label, tr(KINDS[i]));
		lv_obj_set_style_text_font(label, &font_ui_20, 0);
		lv_obj_center(label);
		search_pills[i] = pill;
	}
	paint_search_pills();

	search_keyboard =
		keyboard_create(search_screen, cfg->screen_width, 316, search_field, NULL, "ok", search_accept_cb, NULL);
	switcher_attach_back_gesture(search_screen);
	theme_register_refresh(paint_search_pills);
}

// ---------------------------------------------------------------------------
// the home page
// ---------------------------------------------------------------------------

static lv_obj_t *home_container;
static lv_obj_t *home_title;
static lv_obj_t *settings_btn;
static lv_obj_t *search_btn;

static lv_obj_t *corner_button(gui_config_t *cfg, int slot, const lv_image_dsc_t *glyph, lv_event_cb_t cb) {
	lv_obj_t *button = lv_btn_create(msrv_home_screen);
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

static void open_settings_cb(lv_event_t *e) {
	(void)e;
	if (open_settings_fn) {
		open_settings_fn();
	}
}

static void open_wifi_settings_cb(lv_event_t *e) {
	(void)e;
	switch_screen(wifisettings_screen);
}

static bool wifi_is_connected(void) {
#ifdef HOST_BUILD
	return true;
#else
	wifi_status_t status;
	wifi_get_status(&status);
	return status.state == WIFI_STATE_CONNECTED && status.ip[0] != '\0';
#endif
}

// The home rows: language key and the list each opens.
typedef struct {
	const char *key;
	msrv_list_t list;
} home_row_t;

static const home_row_t HOME_ROWS[] = {
	{"artists", MSRV_L_ARTISTS},
	{"albums", MSRV_L_ALBUMS},
	{"msrv_recently_added", MSRV_L_RECENT},
	{"playlists", MSRV_L_PLAYLISTS},
	{"favourite_tracks", MSRV_L_FAV_TRACKS},
	{"favourite_albums", MSRV_L_FAV_ALBUMS},
	{"music_most_played", MSRV_L_MOST_PLAYED},
};

static void home_row_cb(lv_event_t *e) {
	const home_row_t *row = lv_event_get_user_data(e);
	if (!current || !row) {
		return;
	}
	run_list(current, row->list, NULL, tr(row->key));
}

static void rebuild_home(void) {
	if (!home_container) {
		return;
	}
	lv_obj_clean(home_container);
	if (!current) {
		lv_obj_set_hidden(search_btn, true);
		return;
	}
	lv_label_set_text(home_title, tr(current->name_key));

	bool ready = current->ready();
	bool online = wifi_is_connected();
	lv_obj_set_hidden(search_btn, !(ready && online));

	if (!ready) {
		lv_obj_t *note = lv_label_create(home_container);
		lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
		lv_obj_set_width(note, lv_pct(100));
		lv_obj_add_style(note, &theme_style_text_dim, 0);
		lv_obj_set_style_text_font(note, &font_ui_20, 0);
		lv_label_set_text(note, tr("msrv_not_set_up"));
		lv_obj_t *row = settingsrow_add(home_container, "settings", NULL, open_settings_cb, NULL);
		lv_obj_set_style_margin_top(row, 16, 0);
		return;
	}

	if (!online) {
		lv_obj_t *note = lv_label_create(home_container);
		lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
		lv_obj_set_width(note, lv_pct(100));
		lv_obj_add_style(note, &theme_style_text, 0);
		lv_obj_set_style_text_font(note, &font_ui_22, 0);
		lv_obj_set_style_text_align(note, LV_TEXT_ALIGN_CENTER, 0);
		lv_obj_set_style_pad_hor(note, 4, 0);
		lv_obj_set_style_pad_top(note, 14, 0);
		lv_label_set_text(note, tr("enable_wi_fi_first"));
		lv_obj_t *row = settingsrow_add(home_container, "wi_fi_settings", NULL, open_wifi_settings_cb, NULL);
		lv_obj_set_style_margin_top(row, 16, 0);
		return;
	}

	for (size_t i = 0; i < sizeof(HOME_ROWS) / sizeof(HOME_ROWS[0]); i++) {
		settingsrow_add(home_container, HOME_ROWS[i].key, NULL, home_row_cb, (void *)&HOME_ROWS[i]);
	}
}

static void home_loaded_cb(lv_event_t *e) {
	(void)e;
	msrvcache_set_root(storage_sd_root());
	qobuzart_set_root(storage_sd_root());
	rebuild_home();
}

void msrvpage_open(const msrv_ops_t *ops, void (*open_settings)(void)) {
	if (!ops) {
		return;
	}
	current = ops;
	open_settings_fn = open_settings;
	rebuild_home();
	switch_screen(msrv_home_screen);
}

void msrvpage_source_changed(void) { rebuild_home(); }

bool msrvpage_open_album(const char *tag, const char *album_id, const char *title) {
	const msrv_ops_t *ops = ops_for_tag(tag);
	if (!ops || !album_id || !album_id[0] || !ops->ready()) {
		return false;
	}
	run_list(ops, MSRV_L_ALBUM_TRACKS, album_id, title && title[0] ? title : tr(ops->name_key));
	return true;
}

// ---------------------------------------------------------------------------

static void build_list_page(gui_config_t *cfg) {
	list_screen = lv_obj_create(NULL);
	lv_obj_add_event_cb(list_screen, list_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_add_event_cb(list_screen, list_unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
	list_container = settingsrow_page(list_screen, cfg, "jellyfin");
	list_title = settingsrow_page_title(list_screen);

	list_empty = lv_label_create(list_screen);
	lv_label_set_text(list_empty, tr("no_results"));
	lv_obj_set_style_text_align(list_empty, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_add_style(list_empty, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(list_empty, &font_ui_24, 0);
	lv_obj_align(list_empty, LV_ALIGN_TOP_MID, 0, settingsrow_content_top(cfg) + 100);
	lv_obj_set_hidden(list_empty, true);

	lv_obj_add_event_cb(list_container, list_scrolled_cb, LV_EVENT_SCROLL, NULL);
	switcher_attach_back_gesture(list_screen);
	switcher_set_back_guard(list_screen, list_back_guard);
	switcher_set_back_guard_peek(list_screen, list_back_has_step);
	player_sheet_attach_drag(list_screen, true);
	player_sheet_attach_drag(list_container, true);
}

void msrvpage_init(gui_config_t *cfg) {
	for (int i = 0; i < QOBUZART_SLOTS; i++) {
		slot_owner[i] = -1;
	}

	msrv_home_screen = lv_obj_create(NULL);
	home_container = settingsrow_page(msrv_home_screen, cfg, "jellyfin");
	home_title = settingsrow_page_title(msrv_home_screen);

	settingsrow_title_corner_slots(home_title, cfg, 2);
	settings_btn = corner_button(cfg, 0, &icon_music_settings, open_settings_cb);
	search_btn = corner_button(cfg, 1, &icon_search, open_search_cb);
	lv_obj_set_hidden(search_btn, true);

	build_list_page(cfg);
	build_search_page(cfg);
	build_busy_layer();
	msrvcache_set_slow_start_cb(on_slow_start);
	device_state_add_prepare_cb(msrv_prepare_track);

	lv_timer_create(queue_watch_cb, 1000, NULL);
	art_timer = lv_timer_create(art_poll_cb, 120, NULL);
	lv_timer_pause(art_timer);
	art_drop_timer = lv_timer_create(art_drop_cb, ART_DROP_DELAY_MS, NULL);
	lv_timer_pause(art_drop_timer);
	qobuzart_set_root(storage_sd_root());

	lv_obj_add_event_cb(msrv_home_screen, home_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	switcher_attach_back_gesture(msrv_home_screen);
	player_sheet_attach_drag(msrv_home_screen, true);
	player_sheet_attach_drag(home_container, true);
}
