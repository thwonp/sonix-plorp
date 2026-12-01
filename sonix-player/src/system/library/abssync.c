#include "abssync.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "src/system/library/audiobookdb.h"
#include "src/system/streaming/abs.h"

#define PUSH_EVERY_SECONDS 15

// ---------------------------------------------------------------------------
// Book time <-> file and second, from the marker's list of files
// ---------------------------------------------------------------------------

static const char *base_name(const char *path) {
	const char *slash = strrchr(path, '/');
	return slash ? slash + 1 : path;
}

// The book's time at `seconds` into the file named `name`: the lengths of the
// files before it, plus the second. False for a file the marker does not list.
static bool marker_time(const abs_marker_t *m, const char *name, double seconds, double *out) {
	double before = 0;
	for (int k = 0; k < m->count; k++) {
		if (strcmp(m->names[k], name) == 0) {
			*out = before + (seconds > 0 ? seconds : 0);
			return true;
		}
		before += m->durations[k];
	}
	return false;
}

// The other way: which file a book time falls in, and the second in it. A
// time past the end lands in the last file.
static void marker_place(const abs_marker_t *m, double t, int *index, double *offset) {
	int k = 0;
	if (t < 0) {
		t = 0;
	}
	while (k < m->count - 1 && t >= m->durations[k]) {
		t -= m->durations[k];
		k++;
	}
	*index = k;
	*offset = t;
}

// The folder a book's marker sits in: the book's own folder for a folder book
// (its key minus an album suffix), the file's folder for a book in one file.
static void book_dir(const char *book, char *out, size_t size) {
	snprintf(out, size, "%s", book);
	char *album = strstr(out, "/\x1f");
	if (album) {
		*album = '\0';
		return;
	}
	if (!audiobookdb_is_folder_book(book)) {
		char *slash = strrchr(out, '/');
		if (slash) {
			*slash = '\0';
		}
	}
}

// ---------------------------------------------------------------------------
// The book being played, cached: the observer is called every ten seconds
// ---------------------------------------------------------------------------

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
	char book[512];
	bool loaded;
	bool ours; // has a marker
	abs_marker_t m;
	char dir[512];
	time_t pushed_at;
	double pushed_t; // the last place sent or taken from the server, -1 none
} C = {.pushed_t = -1};

// Set while a place from the server is written here, so it is not sent back.
static __thread bool applying;

// Under the lock. True when `book` is an Audiobookshelf book of this account.
static bool cache_load(const char *book) {
	if (!C.loaded || strcmp(C.book, book) != 0) {
		abs_marker_free(&C.m);
		snprintf(C.book, sizeof(C.book), "%s", book);
		book_dir(book, C.dir, sizeof(C.dir));
		C.ours = abs_marker_read(C.dir, &C.m);
		C.loaded = true;
		C.pushed_at = 0;
		C.pushed_t = -1;
	}
	if (!C.ours) {
		return false;
	}
	char user[ABS_ID_MAX];
	abs_user_id(user, sizeof(user));
	return user[0] && strcmp(user, C.m.user) == 0;
}

void abssync_forget(void) {
	pthread_mutex_lock(&lock);
	abs_marker_free(&C.m);
	C.loaded = false;
	C.book[0] = '\0';
	pthread_mutex_unlock(&lock);
}

bool abssync_book_item(const char *book, char *id, size_t id_size) {
	if (!book || !book[0]) {
		return false;
	}
	pthread_mutex_lock(&lock);
	bool ours = cache_load(book);
	if (ours && id) {
		snprintf(id, id_size, "%s", C.m.id);
	}
	pthread_mutex_unlock(&lock);
	return ours;
}

bool abssync_book_time(const char *book, const char *file, double seconds, char *id, size_t id_size,
					   double *book_seconds, double *duration) {
	if (!book || !file) {
		return false;
	}
	pthread_mutex_lock(&lock);
	bool ok = cache_load(book) && marker_time(&C.m, base_name(file), seconds, book_seconds);
	if (ok) {
		if (id) {
			snprintf(id, id_size, "%s", C.m.id);
		}
		if (duration) {
			*duration = C.m.total;
		}
	}
	pthread_mutex_unlock(&lock);
	return ok;
}

// ---------------------------------------------------------------------------
// The observer
// ---------------------------------------------------------------------------

static void on_position(const char *book, const char *file, double seconds, bool now) {
	if (applying) {
		return;
	}
	char id[ABS_ID_MAX];
	double t = 0, total = 0;
	pthread_mutex_lock(&lock);
	bool send = cache_load(book) && marker_time(&C.m, base_name(file), seconds, &t);
	if (send) {
		snprintf(id, sizeof(id), "%s", C.m.id);
		total = C.m.total;
		time_t wall = time(NULL);
		// 0 s is a stop or a finished book's reset, never a place anyone got
		// to; a place within a second of the last one is already there.
		if (t < 1.0 || fabs(t - C.pushed_t) < 1.0 || (!now && C.pushed_at && wall - C.pushed_at < PUSH_EVERY_SECONDS &&
													  wall >= C.pushed_at)) {
			send = false;
		} else {
			C.pushed_t = t;
			C.pushed_at = wall;
		}
	}
	pthread_mutex_unlock(&lock);
	if (send) {
		abs_push(id, t, total, false, now);
	}
}

static void on_finished(const char *book, bool finished) {
	if (applying) {
		return;
	}
	char id[ABS_ID_MAX];
	double total = 0;
	pthread_mutex_lock(&lock);
	bool send = cache_load(book);
	if (send) {
		snprintf(id, sizeof(id), "%s", C.m.id);
		total = C.m.total;
		C.pushed_t = finished ? total : 0;
		C.pushed_at = time(NULL);
	}
	pthread_mutex_unlock(&lock);
	if (send) {
		abs_push(id, finished ? total : 0, total, finished, true);
	}
}

static const audiobookdb_observer_t OBSERVER = {
	.position = on_position,
	.finished = on_finished,
};

void abssync_init(void) { audiobookdb_set_observer(&OBSERVER); }

// ---------------------------------------------------------------------------
// Opening a book
// ---------------------------------------------------------------------------

int abssync_server_place(const char *book, char *file_out, size_t file_size, double *seconds_out,
						 int timeout_secs) {
	char id[ABS_ID_MAX];
	if (!abssync_book_item(book, id, sizeof(id))) {
		return 0;
	}
	double cur = 0;
	bool fin = false;
	long long last = 0;
	if (abs_progress_get(id, &cur, &fin, &last, timeout_secs) != 1 || last == abs_seen(id)) {
		return 0; // nothing there, no answer, or this player's own place
	}
	abs_seen_set(id, last);

	applying = true;
	if (fin) {
		if (!audiobookdb_is_finished(book)) {
			audiobookdb_mark_finished(book);
		}
		applying = false;
		printf("abs: the server says %s was finished\n", id);
		return 2;
	}
	if (audiobookdb_is_finished(book)) {
		audiobookdb_mark_unfinished(book);
	}
	applying = false;

	int r = 0;
	pthread_mutex_lock(&lock);
	if (cache_load(book)) {
		int k;
		double at;
		marker_place(&C.m, cur, &k, &at);
		snprintf(file_out, file_size, "%s/%s", C.dir, C.m.names[k]);
		*seconds_out = at;
		C.pushed_t = cur; // the save that starts it there is not sent back
		r = 1;
		printf("abs: the server's place wins: file %d at %.0f s\n", k + 1, at);
	}
	pthread_mutex_unlock(&lock);
	return r;
}

// ---------------------------------------------------------------------------
// Marks from the book page
// ---------------------------------------------------------------------------

typedef struct {
	char first[512];
} first_part_t;

static bool first_part_cb(const char *path, const char *title, void *user) {
	(void)title;
	first_part_t *f = user;
	snprintf(f->first, sizeof(f->first), "%s", path);
	return false;
}

void abssync_mark(const char *id, const char *book, double duration, bool finished) {
	if (book && book[0]) {
		applying = true;
		if (finished) {
			audiobookdb_mark_finished(book);
		} else {
			audiobookdb_mark_unfinished(book);
			// From the start, as the server will have it.
			first_part_t f = {""};
			if (audiobookdb_parts_for_each(book, first_part_cb, &f) == 0) {
				snprintf(f.first, sizeof(f.first), "%s", book);
			}
			audiobookdb_save_position(book, f.first, 0);
		}
		applying = false;
		pthread_mutex_lock(&lock);
		if (cache_load(book)) {
			C.pushed_t = finished ? C.m.total : 0;
		}
		pthread_mutex_unlock(&lock);
	}
	abs_push(id, finished ? duration : 0, duration, finished, true);
}
