#include "podcastlists.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "src/system/core/utils.h"
#include "src/system/db/sqlite3.h"

// The lists are arrays in memory, and the table is a copy of them: a list that
// changes is rewritten whole inside a transaction, as podcastsubs.c does with
// the followed podcasts, so the disk holds either the old list or the new one.
// A hundred rows are nothing for SQLite. Paths are kept relative to the card,
// like the episodes' states.
//
//   PODCAST_LISTS(list, pos, episode_id, feed_id, path, title, show, image,
//                 enclosure, mime, published, duration)
//   PRIMARY KEY(list, pos)

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static char card_root[512];
static char db_path[600];
static file_identity_t db_identity;
static volatile unsigned revision;

typedef struct {
	podcastlist_entry_t *items;
	int count;
	int capacity;
} list_t;

static list_t lists[PODCASTLIST_COUNT];

unsigned podcastlists_revision(void) { return revision; }

static bool valid(podcastlist_t list) { return list >= 0 && list < PODCASTLIST_COUNT; }

// ---------------------------------------------------------------------------
// the database
// ---------------------------------------------------------------------------

static void exec(sqlite3 *db, const char *sql) {
	char *error = NULL;
	if (sqlite3_exec(db, sql, NULL, NULL, &error) != SQLITE_OK) {
		fprintf(stderr, "podcastlists: %s\n", error ? error : "unknown error");
		sqlite3_free(error);
	}
}

static sqlite3 *open_db(void) {
	if (!db_path[0]) {
		return NULL;
	}
	sqlite3 *db = NULL;
	if (sqlite3_open(db_path, &db) != SQLITE_OK) {
		fprintf(stderr, "podcastlists: cannot open %s: %s\n", db_path, sqlite3_errmsg(db));
		sqlite3_close(db);
		return NULL;
	}
	sqlite3_busy_timeout(db, 1000);
	exec(db, "PRAGMA synchronous=NORMAL");
	exec(db, "PRAGMA journal_mode=TRUNCATE");
	exec(db, "PRAGMA cache_size=-64");
	exec(db, "CREATE TABLE IF NOT EXISTS PODCAST_LISTS("
			 "list INTEGER, pos INTEGER, episode_id INTEGER DEFAULT 0, feed_id INTEGER DEFAULT 0,"
			 "path TEXT, title TEXT, show TEXT, image TEXT, enclosure TEXT, mime TEXT,"
			 "published INTEGER DEFAULT 0, duration INTEGER DEFAULT 0, PRIMARY KEY(list, pos))");
	return db;
}

static const char *relative(const char *path) {
	size_t n = strlen(card_root);
	if (n > 0 && strncmp(path, card_root, n) == 0 && path[n] == '/') {
		return path + n + 1;
	}
	return path;
}

static void absolute(const char *stored, char *out, size_t size) {
	if (!stored || !stored[0]) {
		out[0] = '\0';
	} else if (stored[0] == '/' || !card_root[0]) {
		snprintf(out, size, "%s", stored);
	} else {
		snprintf(out, size, "%.*s/%.*s", 255, card_root, 255, stored);
	}
}

static void text_into(char *out, size_t size, const unsigned char *text) {
	snprintf(out, size, "%s", text ? (const char *)text : "");
}

// Called with the lock held.
static bool grow(list_t *l, int want) {
	if (want <= l->capacity) {
		return true;
	}
	int capacity = l->capacity ? l->capacity * 2 : 8;
	if (capacity < want) {
		capacity = want;
	}
	if (capacity > PODCASTLIST_MAX) {
		capacity = PODCASTLIST_MAX;
	}
	podcastlist_entry_t *bigger = realloc(l->items, (size_t)capacity * sizeof(*bigger));
	if (!bigger) {
		return false;
	}
	l->items = bigger;
	l->capacity = capacity;
	return want <= capacity;
}

// Called with the lock held.
static void clear_all(void) {
	for (int i = 0; i < PODCASTLIST_COUNT; i++) {
		free(lists[i].items);
		lists[i].items = NULL;
		lists[i].count = 0;
		lists[i].capacity = 0;
	}
}

// Called with the lock held.
static void load(void) {
	clear_all();
	revision++;
	sqlite3 *db = open_db();
	if (!db) {
		return;
	}
	sqlite3_stmt *stmt = NULL;
	if (sqlite3_prepare_v2(db,
						   "SELECT list,episode_id,feed_id,path,title,show,image,enclosure,mime,published,duration"
						   " FROM PODCAST_LISTS ORDER BY list,pos",
						   -1, &stmt, NULL) == SQLITE_OK) {
		while (sqlite3_step(stmt) == SQLITE_ROW) {
			int which = sqlite3_column_int(stmt, 0);
			if (!valid((podcastlist_t)which)) {
				continue;
			}
			list_t *l = &lists[which];
			if (l->count >= PODCASTLIST_MAX || !grow(l, l->count + 1)) {
				continue;
			}
			podcastlist_entry_t *e = &l->items[l->count];
			memset(e, 0, sizeof(*e));
			e->episode.id = (long long)sqlite3_column_int64(stmt, 1);
			e->episode.feed_id = (long long)sqlite3_column_int64(stmt, 2);
			absolute((const char *)sqlite3_column_text(stmt, 3), e->path, sizeof(e->path));
			text_into(e->episode.title, sizeof(e->episode.title), sqlite3_column_text(stmt, 4));
			text_into(e->episode.feed_title, sizeof(e->episode.feed_title), sqlite3_column_text(stmt, 5));
			text_into(e->episode.image, sizeof(e->episode.image), sqlite3_column_text(stmt, 6));
			text_into(e->episode.enclosure, sizeof(e->episode.enclosure), sqlite3_column_text(stmt, 7));
			text_into(e->episode.mime, sizeof(e->episode.mime), sqlite3_column_text(stmt, 8));
			e->episode.published = (long)sqlite3_column_int64(stmt, 9);
			e->episode.duration_secs = sqlite3_column_int(stmt, 10);
			l->count++;
		}
		sqlite3_finalize(stmt);
	}
	sqlite3_close(db);
	file_identity_read(db_path, &db_identity);
}

// Writes list `which` through. Called with the lock held.
static void save(podcastlist_t which) {
	revision++;
	sqlite3 *db = open_db();
	if (!db) {
		return;
	}
	exec(db, "BEGIN");
	char sql[80];
	snprintf(sql, sizeof(sql), "DELETE FROM PODCAST_LISTS WHERE list=%d", (int)which);
	exec(db, sql);
	sqlite3_stmt *stmt = NULL;
	if (sqlite3_prepare_v2(db,
						   "INSERT INTO PODCAST_LISTS(list,pos,episode_id,feed_id,path,title,show,image,enclosure,"
						   "mime,published,duration) VALUES(?,?,?,?,?,?,?,?,?,?,?,?)",
						   -1, &stmt, NULL) == SQLITE_OK) {
		const list_t *l = &lists[which];
		for (int i = 0; i < l->count; i++) {
			const podcastlist_entry_t *e = &l->items[i];
			sqlite3_bind_int(stmt, 1, (int)which);
			sqlite3_bind_int(stmt, 2, i);
			sqlite3_bind_int64(stmt, 3, (sqlite3_int64)e->episode.id);
			sqlite3_bind_int64(stmt, 4, (sqlite3_int64)e->episode.feed_id);
			sqlite3_bind_text(stmt, 5, e->path[0] ? relative(e->path) : "", -1, SQLITE_STATIC);
			sqlite3_bind_text(stmt, 6, e->episode.title, -1, SQLITE_STATIC);
			sqlite3_bind_text(stmt, 7, e->episode.feed_title, -1, SQLITE_STATIC);
			sqlite3_bind_text(stmt, 8, e->episode.image, -1, SQLITE_STATIC);
			sqlite3_bind_text(stmt, 9, e->episode.enclosure, -1, SQLITE_STATIC);
			sqlite3_bind_text(stmt, 10, e->episode.mime, -1, SQLITE_STATIC);
			sqlite3_bind_int64(stmt, 11, (sqlite3_int64)e->episode.published);
			sqlite3_bind_int(stmt, 12, e->episode.duration_secs);
			if (sqlite3_step(stmt) != SQLITE_DONE) {
				fprintf(stderr, "podcastlists: write failed: %s\n", sqlite3_errmsg(db));
			}
			sqlite3_reset(stmt);
		}
		sqlite3_finalize(stmt);
	}
	exec(db, "COMMIT");
	sqlite3_close(db);
	file_identity_read(db_path, &db_identity);
}

// ---------------------------------------------------------------------------
// setup
// ---------------------------------------------------------------------------

void podcastlists_set_root(const char *sd_root) {
	pthread_mutex_lock(&lock);
	if (!sd_root || !sd_root[0]) {
		card_root[0] = '\0';
		db_path[0] = '\0';
		clear_all();
		revision++;
	} else {
		snprintf(card_root, sizeof(card_root), "%s", sd_root);
		char dir[560];
		snprintf(dir, sizeof(dir), "%.500s/.local", sd_root);
		mkdir(dir, 0777);
		snprintf(db_path, sizeof(db_path), "%s/podcast.db", dir);
		load();
	}
	pthread_mutex_unlock(&lock);
}

void podcastlists_reload_if_replaced(void) {
	pthread_mutex_lock(&lock);
	if (db_path[0] && file_identity_changed(db_path, &db_identity)) {
		load();
	}
	pthread_mutex_unlock(&lock);
}

// ---------------------------------------------------------------------------
// asking
// ---------------------------------------------------------------------------

static bool same(const podcastlist_entry_t *e, long long episode_id, const char *path) {
	if (episode_id > 0 && e->episode.id == episode_id) {
		return true;
	}
	return path && path[0] && e->path[0] && strcmp(path, e->path) == 0;
}

// Called with the lock held.
static int find_locked(podcastlist_t list, long long episode_id, const char *path) {
	const list_t *l = &lists[list];
	for (int i = 0; i < l->count; i++) {
		if (same(&l->items[i], episode_id, path)) {
			return i;
		}
	}
	return -1;
}

int podcastlists_count(podcastlist_t list) {
	if (!valid(list)) {
		return 0;
	}
	pthread_mutex_lock(&lock);
	int n = lists[list].count;
	pthread_mutex_unlock(&lock);
	return n;
}

bool podcastlists_get(podcastlist_t list, int index, podcastlist_entry_t *out) {
	if (!valid(list) || !out) {
		return false;
	}
	pthread_mutex_lock(&lock);
	bool ok = index >= 0 && index < lists[list].count;
	if (ok) {
		*out = lists[list].items[index];
	}
	pthread_mutex_unlock(&lock);
	return ok;
}

int podcastlists_snapshot(podcastlist_t list, podcastlist_entry_t *out, int max) {
	if (!valid(list) || !out || max <= 0) {
		return 0;
	}
	pthread_mutex_lock(&lock);
	int n = lists[list].count < max ? lists[list].count : max;
	if (n > 0) {
		memcpy(out, lists[list].items, (size_t)n * sizeof(*out));
	}
	pthread_mutex_unlock(&lock);
	return n;
}

int podcastlists_find(podcastlist_t list, long long episode_id, const char *path) {
	if (!valid(list)) {
		return -1;
	}
	pthread_mutex_lock(&lock);
	int k = find_locked(list, episode_id, path);
	pthread_mutex_unlock(&lock);
	return k;
}

bool podcastlists_is_favourite(long long episode_id, const char *path) {
	return podcastlists_find(PODCASTLIST_FAVOURITES, episode_id, path) >= 0;
}

// ---------------------------------------------------------------------------
// changing
// ---------------------------------------------------------------------------

// Called with the lock held. Moves entry `from` to `to` in memory only.
static void shift(list_t *l, int from, int to) {
	if (from == to) {
		return;
	}
	podcastlist_entry_t moving = l->items[from];
	if (from < to) {
		memmove(&l->items[from], &l->items[from + 1], (size_t)(to - from) * sizeof(moving));
	} else {
		memmove(&l->items[to + 1], &l->items[to], (size_t)(from - to) * sizeof(moving));
	}
	l->items[to] = moving;
}

bool podcastlists_put(podcastlist_t list, const podcastlist_entry_t *entry, int at) {
	if (!valid(list) || !entry || (entry->episode.id <= 0 && !entry->path[0])) {
		return false;
	}
	pthread_mutex_lock(&lock);
	list_t *l = &lists[list];
	int k = find_locked(list, entry->episode.id, entry->path);
	if (k < 0) {
		if (l->count >= PODCASTLIST_MAX) {
			l->count = PODCASTLIST_MAX - 1; // the last one makes room
		}
		if (!grow(l, l->count + 1)) {
			pthread_mutex_unlock(&lock);
			return false;
		}
		k = l->count++;
		l->items[k] = *entry;
	} else {
		// What the newer record knows: a file, an address.
		podcastlist_entry_t *e = &l->items[k];
		if (entry->path[0]) {
			snprintf(e->path, sizeof(e->path), "%s", entry->path);
		}
		if (entry->episode.id > 0 && entry->episode.enclosure[0]) {
			e->episode = entry->episode;
		}
	}
	if (at < 0 || at >= l->count) {
		at = l->count - 1;
	}
	shift(l, k, at);
	save(list);
	pthread_mutex_unlock(&lock);
	return true;
}

void podcastlists_remove(podcastlist_t list, int index) {
	if (!valid(list)) {
		return;
	}
	pthread_mutex_lock(&lock);
	list_t *l = &lists[list];
	if (index >= 0 && index < l->count) {
		memmove(&l->items[index], &l->items[index + 1], (size_t)(l->count - index - 1) * sizeof(l->items[0]));
		l->count--;
		save(list);
	}
	pthread_mutex_unlock(&lock);
}

void podcastlists_move(podcastlist_t list, int from, int to) {
	if (!valid(list)) {
		return;
	}
	pthread_mutex_lock(&lock);
	list_t *l = &lists[list];
	if (from >= 0 && from < l->count && to >= 0 && to < l->count && from != to) {
		shift(l, from, to);
		save(list);
	}
	pthread_mutex_unlock(&lock);
}

void podcastlists_replace(podcastlist_t list, const podcastlist_entry_t *entries, int count) {
	if (!valid(list) || count < 0 || (count > 0 && !entries)) {
		return;
	}
	if (count > PODCASTLIST_MAX) {
		count = PODCASTLIST_MAX;
	}
	pthread_mutex_lock(&lock);
	list_t *l = &lists[list];
	if (count == 0 || grow(l, count)) {
		if (count > 0) {
			memcpy(l->items, entries, (size_t)count * sizeof(*entries));
		}
		l->count = count;
		save(list);
	}
	pthread_mutex_unlock(&lock);
}

void podcastlists_downloaded(long long episode_id, const char *path) {
	if (episode_id <= 0 || !path || !path[0]) {
		return;
	}
	pthread_mutex_lock(&lock);
	for (int which = 0; which < PODCASTLIST_COUNT; which++) {
		list_t *l = &lists[which];
		bool changed = false;
		for (int i = 0; i < l->count; i++) {
			if (l->items[i].episode.id == episode_id && strcmp(l->items[i].path, path) != 0) {
				snprintf(l->items[i].path, sizeof(l->items[i].path), "%s", path);
				changed = true;
			}
		}
		if (changed) {
			save((podcastlist_t)which);
		}
	}
	pthread_mutex_unlock(&lock);
}

void podcastlists_forget(const char *path) {
	if (!path || !path[0]) {
		return;
	}
	pthread_mutex_lock(&lock);
	for (int which = 0; which < PODCASTLIST_COUNT; which++) {
		list_t *l = &lists[which];
		bool changed = false;
		for (int i = 0; i < l->count;) {
			podcastlist_entry_t *e = &l->items[i];
			if (strcmp(e->path, path) != 0) {
				i++;
				continue;
			}
			changed = true;
			if (e->episode.id > 0) {
				e->path[0] = '\0';
				i++;
			} else {
				memmove(e, e + 1, (size_t)(l->count - i - 1) * sizeof(*e));
				l->count--;
			}
		}
		if (changed) {
			save((podcastlist_t)which);
		}
	}
	pthread_mutex_unlock(&lock);
}
