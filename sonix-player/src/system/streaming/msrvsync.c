#include "msrvsync.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "src/system/audio/audio.h"
#include "src/system/core/config.h"
#include "src/system/core/utils.h"
#include "src/system/net/wifi.h"
#include "src/system/playback/playlist.h"
#include "src/system/streaming/jellyfin.h"
#include "src/system/streaming/msrvcache.h"
#include "src/system/streaming/plex.h"

#define TAG_MAX 16
#define PLAYED_AT 0.90			 // where both servers count a play
#define PLAYS_RETRY_SECS 60		 // a queue of offline plays is tried again this often
#define JOBS_MAX 32

// ---------------------------------------------------------------------------
// The servers
// ---------------------------------------------------------------------------

static const msrv_ops_t *const SOURCES[] = {
	&jellyfin_ops,
	&plex_ops,
};

int msrvsync_source_count(void) { return (int)(sizeof(SOURCES) / sizeof(SOURCES[0])); }

const msrv_ops_t *msrvsync_source(int index) {
	return index >= 0 && index < msrvsync_source_count() ? SOURCES[index] : NULL;
}

const msrv_ops_t *msrvsync_ops(const char *tag) {
	for (int i = 0; tag && i < msrvsync_source_count(); i++) {
		if (strcmp(SOURCES[i]->tag, tag) == 0) {
			return SOURCES[i];
		}
	}
	return NULL;
}

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

// The last path asked about, so the once-a-second tick and the star do not
// read a sidecar off the card every time.
static char last_path[512];
static char last_tag[TAG_MAX];
static char last_id[MSRV_ID_MAX];
static bool last_found;

// A download's sidecar ("<file>.tags") carries msrv_tag= and msrv_id= (see
// msrvdl.c).
static bool sidecar_ref(const char *path, char *tag, size_t tag_size, char *id, size_t id_size) {
	char p[600];
	if ((size_t)snprintf(p, sizeof(p), "%.560s.tags", path) >= sizeof(p)) {
		return false;
	}
	FILE *f = fopen(p, "r");
	if (!f) {
		return false;
	}
	char line[256];
	tag[0] = id[0] = '\0';
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (strncmp(line, "msrv_tag=", 9) == 0) {
			snprintf(tag, tag_size, "%.*s", (int)tag_size - 1, line + 9);
		} else if (strncmp(line, "msrv_id=", 8) == 0) {
			snprintf(id, id_size, "%.*s", (int)id_size - 1, line + 8);
		}
	}
	fclose(f);
	return tag[0] && id[0] && msrvsync_ops(tag) != NULL;
}

bool msrvsync_track_of(const char *path, char *tag, size_t tag_size, char *id, size_t id_size) {
	if (tag && tag_size) {
		tag[0] = '\0';
	}
	if (id && id_size) {
		id[0] = '\0';
	}
	if (!path || !path[0]) {
		return false;
	}
	char t[TAG_MAX], i[MSRV_ID_MAX];
	bool found;
	pthread_mutex_lock(&lock);
	bool cached = strcmp(path, last_path) == 0;
	if (cached) {
		found = last_found;
		snprintf(t, sizeof(t), "%s", last_tag);
		snprintf(i, sizeof(i), "%s", last_id);
	}
	pthread_mutex_unlock(&lock);
	if (!cached) {
		found = msrvcache_track_of(path, t, sizeof(t), i, sizeof(i)) || sidecar_ref(path, t, sizeof(t), i, sizeof(i));
		if (!found) {
			t[0] = i[0] = '\0';
		}
		pthread_mutex_lock(&lock);
		snprintf(last_path, sizeof(last_path), "%s", path);
		snprintf(last_tag, sizeof(last_tag), "%s", t);
		snprintf(last_id, sizeof(last_id), "%s", i);
		last_found = found;
		pthread_mutex_unlock(&lock);
	}
	if (found) {
		if (tag && tag_size) {
			snprintf(tag, tag_size, "%s", t);
		}
		if (id && id_size) {
			snprintf(id, id_size, "%s", i);
		}
	}
	return found;
}

// ---------------------------------------------------------------------------
// The favourites mirror: what lists and lookups said, newest kept
// ---------------------------------------------------------------------------

#define FAV_MAX 256

typedef struct {
	char tag[TAG_MAX];
	char id[MSRV_ID_MAX];
	bool on;
} fav_t;

static fav_t favs[FAV_MAX];
static int fav_next;

// Caller holds the lock.
static fav_t *fav_find(const char *tag, const char *id) {
	for (int i = 0; i < FAV_MAX; i++) {
		if (favs[i].id[0] && strcmp(favs[i].id, id) == 0 && strcmp(favs[i].tag, tag) == 0) {
			return &favs[i];
		}
	}
	return NULL;
}

// Caller holds the lock.
static void fav_put(const char *tag, const char *id, bool on) {
	if (!tag || !id || !id[0]) {
		return;
	}
	fav_t *f = fav_find(tag, id);
	if (!f) {
		f = &favs[fav_next];
		fav_next = (fav_next + 1) % FAV_MAX;
		snprintf(f->tag, sizeof(f->tag), "%s", tag);
		snprintf(f->id, sizeof(f->id), "%s", id);
	}
	f->on = on;
}

void msrvsync_note_items(const char *tag, const msrv_item_t *items, int count) {
	pthread_mutex_lock(&lock);
	for (int i = 0; i < count; i++) {
		if (items[i].kind == MSRV_ITEM_TRACK || items[i].kind == MSRV_ITEM_ALBUM) {
			fav_put(tag, items[i].id, items[i].favourite);
		}
	}
	pthread_mutex_unlock(&lock);
}

bool msrvsync_is_favourite(const char *tag, const char *id, bool *known) {
	pthread_mutex_lock(&lock);
	fav_t *f = tag && id ? fav_find(tag, id) : NULL;
	bool on = f && f->on;
	if (known) {
		*known = f != NULL;
	}
	pthread_mutex_unlock(&lock);
	return on;
}

static void (*changed_cb)(void);

void msrvsync_set_changed_cb(void (*cb)(void)) { changed_cb = cb; }

// ---------------------------------------------------------------------------
// The worker
// ---------------------------------------------------------------------------

typedef enum {
	J_TIMELINE,
	J_FAV_SET,
	J_FAV_GET,
	J_PLAYS,
} job_kind_t;

typedef struct {
	job_kind_t kind;
	char tag[TAG_MAX];
	char id[MSRV_ID_MAX];
	char state[12];
	long at_ms, len_ms;
	bool counted; // the 90% report: kept as an offline play if it fails
	bool album, on;
	void (*done)(bool ok, void *user);
	void *user;
} job_t;

static pthread_cond_t ready = PTHREAD_COND_INITIALIZER;
static job_t jobs[JOBS_MAX];
static int job_head, job_count;
static bool worker_busy;
static bool worker_started;

static void *worker_main(void *arg);

static void push(const job_t *job) {
	pthread_mutex_lock(&lock);
	if (!worker_started) {
		pthread_t thread;
		if (pthread_create(&thread, NULL, worker_main, NULL) == 0) {
			pthread_detach(thread);
			worker_started = true;
		}
	}
	if (job_count == JOBS_MAX) {
		// Full: a server that does not answer. The oldest goes -- a report
		// that old says nothing any more.
		job_head = (job_head + 1) % JOBS_MAX;
		job_count--;
	}
	jobs[(job_head + job_count) % JOBS_MAX] = *job;
	job_count++;
	pthread_cond_signal(&ready);
	pthread_mutex_unlock(&lock);
}

bool msrvsync_network_wanted(void) {
	pthread_mutex_lock(&lock);
	bool wanted = job_count > 0 || worker_busy;
	pthread_mutex_unlock(&lock);
	return wanted;
}

// --- plays made offline ----------------------------------------------------

static pthread_mutex_t plays_lock = PTHREAD_MUTEX_INITIALIZER;
static bool plays_pending; // something may be in the file
static time_t plays_tried;

static void plays_path(char *out, size_t size, bool sending) {
	const char *cfg = config_path();
	const char *slash = cfg ? strrchr(cfg, '/') : NULL;
	const char *name = sending ? "msrv_plays.sending" : "msrv_plays.tsv";
	if (slash) {
		snprintf(out, size, "%.*s/%s", (int)(slash - cfg), cfg, name);
	} else {
		snprintf(out, size, "%s", name);
	}
}

static void plays_add(const char *tag, const char *id) {
	char p[600];
	plays_path(p, sizeof(p), false);
	pthread_mutex_lock(&plays_lock);
	FILE *f = fopen(p, "a");
	if (f) {
		fprintf(f, "%s\t%s\n", tag, id);
		fclose(f);
		plays_pending = true;
	}
	pthread_mutex_unlock(&plays_lock);
	fprintf(stderr, "msrv: %s/%s played offline, kept for later\n", tag, id);
}

// The file being sent is set aside first, so a play made meanwhile is not
// lost; one the server does not take goes back.
static void plays_send(void) {
	char p[600], s[600], line[128];
	plays_path(p, sizeof(p), false);
	plays_path(s, sizeof(s), true);
	pthread_mutex_lock(&plays_lock);
	if (access(s, F_OK) != 0) {
		rename(p, s); // one left by a restart goes first
	}
	plays_pending = false;
	pthread_mutex_unlock(&plays_lock);
	FILE *f = fopen(s, "r");
	if (!f) {
		return;
	}
	int sent = 0, kept = 0;
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		char *tab = strchr(line, '\t');
		if (!tab) {
			continue;
		}
		*tab = '\0';
		const msrv_ops_t *ops = msrvsync_ops(line);
		if (!ops) {
			continue; // a server this build does not know: dropped
		}
		if (ops->ready() && ops->scrobble(tab + 1)) {
			sent++;
		} else {
			plays_add(line, tab + 1);
			kept++;
		}
	}
	fclose(f);
	unlink(s);
	if (sent || kept) {
		fprintf(stderr, "msrv: %d plays made offline sent%s\n", sent, kept ? ", some kept" : "");
	}
}

static void run_job(job_t *j) {
	const msrv_ops_t *ops = msrvsync_ops(j->tag);
	switch (j->kind) {
	case J_TIMELINE: {
		bool ok = ops && ops->ready() && ops->timeline(j->id, j->state, j->at_ms, j->len_ms);
		if (!ok && j->counted && ops) {
			plays_add(j->tag, j->id); // the play the server did not hear about
		}
		if (ok && plays_pending) {
			plays_send(); // the server answers: what was kept goes now
		}
		break;
	}
	case J_FAV_SET: {
		bool ok = ops && ops->ready() && ops->set_favourite(j->id, j->album, j->on);
		if (!ok) {
			pthread_mutex_lock(&lock);
			fav_put(j->tag, j->id, !j->on);
			pthread_mutex_unlock(&lock);
		}
		if (j->done) {
			j->done(ok, j->user);
		}
		break;
	}
	case J_FAV_GET: {
		bool on = false;
		if (ops && ops->ready() && ops->get_favourite(j->id, &on)) {
			bool was_known = false;
			bool was = msrvsync_is_favourite(j->tag, j->id, &was_known);
			pthread_mutex_lock(&lock);
			fav_put(j->tag, j->id, on);
			pthread_mutex_unlock(&lock);
			if ((!was_known || was != on) && changed_cb) {
				changed_cb();
			}
		}
		break;
	}
	case J_PLAYS:
		plays_send();
		break;
	}
}

static void *worker_main(void *arg) {
	(void)arg;
	thread_be_background("msrv sync");
	for (;;) {
		pthread_mutex_lock(&lock);
		while (job_count == 0) {
			worker_busy = false;
			pthread_cond_wait(&ready, &lock);
		}
		job_t job = jobs[job_head];
		job_head = (job_head + 1) % JOBS_MAX;
		job_count--;
		worker_busy = true;
		pthread_mutex_unlock(&lock);
		run_job(&job);
	}
	return NULL;
}

void msrvsync_favourite_set(const char *tag, const char *id, bool album, bool on, void (*done)(bool ok, void *user),
							void *user) {
	if (!msrvsync_ops(tag) || !id || !id[0]) {
		if (done) {
			done(false, user);
		}
		return;
	}
	pthread_mutex_lock(&lock);
	fav_put(tag, id, on);
	pthread_mutex_unlock(&lock);
	job_t j = {.kind = J_FAV_SET, .album = album, .on = on, .done = done, .user = user};
	snprintf(j.tag, sizeof(j.tag), "%s", tag);
	snprintf(j.id, sizeof(j.id), "%s", id);
	push(&j);
}

// ---------------------------------------------------------------------------
// The tick (interface thread)
// ---------------------------------------------------------------------------

static bool online(void) {
#ifdef HOST_BUILD
	return true;
#else
	wifi_status_t status;
	wifi_get_status(&status);
	return status.state == WIFI_STATE_CONNECTED && status.ip[0] != '\0';
#endif
}

static char tk_tag[TAG_MAX];
static char tk_id[MSRV_ID_MAX];
static int tk_state = -1; // what was reported last: -1 nothing, 0 stopped, 1 playing, 2 paused
static uint32_t tk_ms;
static bool tk_counted;
static double tk_at;
static char added_tag[TAG_MAX];
static char added_id[MSRV_ID_MAX];
static time_t added_at;

static uint32_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint32_t)(ts.tv_sec * 1000u + (uint32_t)(ts.tv_nsec / 1000000));
}

static void push_timeline(const char *tag, const char *id, int state, double at, double len, bool counted) {
	static const char *const NAMES[] = {"stopped", "playing", "paused"};
	job_t j = {.kind = J_TIMELINE, .at_ms = (long)(at * 1000), .len_ms = (long)(len * 1000), .counted = counted};
	snprintf(j.tag, sizeof(j.tag), "%s", tag);
	snprintf(j.id, sizeof(j.id), "%s", id);
	snprintf(j.state, sizeof(j.state), "%s", NAMES[state]);
	push(&j);
}

// The queue has moved on to another file that is not playing yet: playback was
// stopped only while the next track downloads (msrvpage's prepare callback).
static bool changing_track(const char *file) {
	char path[512];
	int index = playlist_current_index();
	return index >= 0 && playlist_path_at(index, path, sizeof(path)) && strcmp(path, file) != 0;
}

void msrvsync_tick(const char *file, int status, double at, double len) {
	int state = status == AUDIO_STATUS_PLAYING ? 1 : status == AUDIO_STATUS_PAUSED ? 2 : 0;
	char tag[TAG_MAX] = "", id[MSRV_ID_MAX] = "";
	msrvsync_track_of(file, tag, sizeof(tag), id, sizeof(id));
	uint32_t now = now_ms();

	if (strcmp(id, tk_id) != 0 || strcmp(tag, tk_tag) != 0) {
		// A "stopped" for the track that ends only when what follows is not
		// this server's, and only when it did play.
		if (tk_id[0] && tk_state > 0 && strcmp(tag, tk_tag) != 0 && online()) {
			push_timeline(tk_tag, tk_id, 0, tk_at, 0, false);
		}
		snprintf(tk_tag, sizeof(tk_tag), "%s", tag);
		snprintf(tk_id, sizeof(tk_id), "%s", id);
		tk_state = -1;
		tk_counted = false;
		// The star needs to know; lists said it for most tracks already.
		bool known = false;
		msrvsync_is_favourite(tag, id, &known);
		const msrv_ops_t *ops = msrvsync_ops(tag);
		if (id[0] && !known && ops && ops->ready() && online()) {
			job_t j = {.kind = J_FAV_GET};
			snprintf(j.tag, sizeof(j.tag), "%s", tag);
			snprintf(j.id, sizeof(j.id), "%s", id);
			push(&j);
		}
	}

	// A queue of plays left by the last run goes once there is a network.
	static bool checked_leftovers;
	if (!checked_leftovers) {
		checked_leftovers = true;
		char p[600], sp[600];
		plays_path(p, sizeof(p), false);
		plays_path(sp, sizeof(sp), true);
		plays_pending = access(p, F_OK) == 0 || access(sp, F_OK) == 0;
	}

	bool net = online();
	if (net && plays_pending && time(NULL) - plays_tried >= PLAYS_RETRY_SECS) {
		plays_tried = time(NULL);
		job_t j = {.kind = J_PLAYS};
		push(&j);
	}

	const msrv_ops_t *ops = msrvsync_ops(tk_tag);
	if (!tk_id[0] || !ops || !ops->ready()) {
		return;
	}
	if (state > 0) {
		tk_at = at;
	}
	if (net) {
		bool report = true;
		if (state == 0 && (tk_state <= 0 || changing_track(file))) {
			report = false; // never a "stopped" for what has not played, nor mid-change
		} else if (state == tk_state && (state != 1 || now - tk_ms < (uint32_t)ops->timeline_ms)) {
			report = false;
		}
		if (report) {
			tk_state = state;
			tk_ms = now;
			push_timeline(tk_tag, tk_id, state, at, len, false);
		}
	}

	// The play counts at 90%: a report the moment it is crossed, or, with no
	// network, a play kept for later. Once per play -- the same track again
	// within its own length is a hiccup, not a second play.
	if (!tk_counted && len > 0 && at >= len * PLAYED_AT && state > 0) {
		tk_counted = true;
		if (!net) {
			if (strcmp(added_id, tk_id) != 0 || strcmp(added_tag, tk_tag) != 0 || time(NULL) - added_at > (time_t)len) {
				plays_add(tk_tag, tk_id);
				snprintf(added_tag, sizeof(added_tag), "%s", tk_tag);
				snprintf(added_id, sizeof(added_id), "%s", tk_id);
				added_at = time(NULL);
			}
			return;
		}
		tk_ms = now;
		tk_state = state;
		push_timeline(tk_tag, tk_id, state, at, len, true);
	}
}
