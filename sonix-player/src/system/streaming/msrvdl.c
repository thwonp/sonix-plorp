#include "msrvdl.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "src/system/core/utils.h"
#include "src/system/net/http.h"
#include "src/system/streaming/msrvsync.h"
#include "src/system/streaming/podcastdl.h"

#define INDEX_NAME ".msrv-downloads.tsv"
#define PAGE 50
#define URL_MAX 1024
#define CHUNK (64 * 1024)
#define OPEN_TIMEOUT 30
#define COVER_MAX (4 * 1024 * 1024)

typedef struct {
	unsigned seq;
	char tag[16];
	msrv_item_t item;
} unit_t;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
static char root[512];
static unit_t queue[MSRVDL_QUEUE_MAX];
static int queued;
static unsigned next_seq = 1;
static bool thread_started;

// The entry running (queue[0] while `running`), and its progress.
static bool running;
static volatile bool cancel_running;
static http_stream_t *stream; // under the lock, NULL outside a body
static int cur_track, cur_tracks, cur_percent;

static void (*finished_cb)(const char *title, const char *error);

void msrvdl_set_finished_cb(void (*cb)(const char *title, const char *error)) { finished_cb = cb; }

// Caller holds the lock.
static void stop_running(void) {
	if (running) {
		cancel_running = true;
		if (stream) {
			http_stream_wake(stream);
		}
	}
}

void msrvdl_set_root(const char *card_root) {
	pthread_mutex_lock(&lock);
	if (!card_root || !card_root[0]) {
		stop_running();
		queued = running ? 1 : 0; // what waits is dropped with the card
		root[0] = '\0';
	} else {
		snprintf(root, sizeof(root), "%s", card_root);
	}
	pthread_mutex_unlock(&lock);
}

// <root>/Music/<folder>
static bool server_dir(const msrv_ops_t *ops, char *out, size_t size) {
	pthread_mutex_lock(&lock);
	bool ok = root[0] != '\0';
	if (ok) {
		snprintf(out, size, "%s/Music/%s", root, ops->folder);
	}
	pthread_mutex_unlock(&lock);
	return ok;
}

static void mkdirs(const char *path) {
	char p[1024];
	snprintf(p, sizeof(p), "%s", path);
	for (char *c = p + 1; *c; c++) {
		if (*c == '/') {
			*c = '\0';
			mkdir(p, 0755);
			*c = '/';
		}
	}
	mkdir(p, 0755);
}

// ---------------------------------------------------------------------------
// The index
// ---------------------------------------------------------------------------

// The path under the server folder of `id`, from the index, if it is still
// there.
static bool index_lookup(const char *dir, const char *id, char *out, size_t size) {
	char p[700], line[1024];
	snprintf(p, sizeof(p), "%s/" INDEX_NAME, dir);
	FILE *f = fopen(p, "r");
	if (!f) {
		return false;
	}
	bool found = false;
	size_t n = strlen(id);
	while (!found && fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (strncmp(line, id, n) == 0 && line[n] == '\t') {
			snprintf(out, size, "%s/%s", dir, line + n + 1);
			struct stat st;
			found = stat(out, &st) == 0 && st.st_size > 0;
		}
	}
	fclose(f);
	return found;
}

static void index_add(const char *dir, const char *id, const char *rel) {
	char p[700];
	snprintf(p, sizeof(p), "%s/" INDEX_NAME, dir);
	FILE *f = fopen(p, "a");
	if (f) {
		fprintf(f, "%s\t%s\n", id, rel);
		fclose(f);
	}
}

void msrvdl_find_local(const char *tag, const char *const *ids, int count, char (*paths)[512]) {
	for (int i = 0; i < count; i++) {
		paths[i][0] = '\0';
	}
	const msrv_ops_t *ops = msrvsync_ops(tag);
	char dir[600], p[700], line[1024];
	if (!ops || !server_dir(ops, dir, sizeof(dir))) {
		return;
	}
	snprintf(p, sizeof(p), "%s/" INDEX_NAME, dir);
	FILE *f = fopen(p, "r");
	if (!f) {
		return;
	}
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		char *tab = strchr(line, '\t');
		if (!tab) {
			continue;
		}
		*tab = '\0';
		for (int i = 0; i < count; i++) {
			if (!paths[i][0] && strcmp(ids[i], line) == 0) {
				char full[1100];
				snprintf(full, sizeof(full), "%s/%s", dir, tab + 1);
				struct stat st;
				size_t len = strlen(full);
				if (len < sizeof(paths[0]) && stat(full, &st) == 0 && st.st_size > 0) {
					memcpy(paths[i], full, len + 1);
				}
			}
		}
	}
	fclose(f);
}

// ---------------------------------------------------------------------------
// One track
// ---------------------------------------------------------------------------

static void safe(const char *name, const char *fallback, char *out, size_t size) {
	char cut[100];
	snprintf(cut, sizeof(cut), "%.99s", name && name[0] ? name : fallback); // stays well inside a FAT name
	podcastdl_safe_name(cut, fallback, out, size);
}

static void write_sidecar(const char *path, const char *tag, const msrv_item_t *t, const char *album_artist) {
	char p[1120];
	snprintf(p, sizeof(p), "%s.tags", path);
	FILE *f = fopen(p, "w");
	if (!f) {
		return;
	}
	fprintf(f, "title=%s\nartist=%s\nalbum=%s\nalbum_artist=%s\n", t->title, t->artist, t->album, album_artist);
	if (t->number > 0) {
		fprintf(f, "track=%d\n", t->number);
	}
	fprintf(f, "msrv_tag=%s\nmsrv_id=%s\n", tag, t->id);
	fclose(f);
}

static void fetch_cover(const msrv_ops_t *ops, const msrv_item_t *t, const char *album_dir) {
	char p[1100], url[URL_MAX];
	snprintf(p, sizeof(p), "%s/cover.jpg", album_dir);
	struct stat st;
	if (stat(p, &st) == 0 || !t->cover[0] || !ops->cover_url(t->cover, 500, url, sizeof(url))) {
		return;
	}
	char *body = NULL;
	size_t len = 0;
	if (http_get(url, &body, &len, COVER_MAX, 20) && body && len > 0) {
		char tmp[1110];
		snprintf(tmp, sizeof(tmp), "%s.part", p);
		FILE *f = fopen(tmp, "wb");
		if (f) {
			bool ok = fwrite(body, 1, len, f) == len;
			ok = fclose(f) == 0 && ok;
			if (!ok || rename(tmp, p) != 0) {
				remove(tmp);
			}
		}
	}
	free(body);
}

// Downloads one track into the server folder. NULL when done (or already
// there), else why not.
static const char *download_track(const msrv_ops_t *ops, const char *tag, const msrv_item_t *t,
								  const char *folder_artist) {
	char dir[600], existing[1100];
	if (!server_dir(ops, dir, sizeof(dir))) {
		return "msrv_no_card";
	}
	if (index_lookup(dir, t->id, existing, sizeof(existing))) {
		return NULL; // downloaded before
	}
	char url[URL_MAX], ext[16];
	if (!ops->download_url(t, url, sizeof(url), ext, sizeof(ext))) {
		const char *why = ops->last_error();
		return why ? why : "msrv_server_error";
	}

	char artist[110], album[110], title[110], rel[400], album_dir[1000], path[1100], part[1110];
	const char *album_artist = folder_artist && folder_artist[0] ? folder_artist : t->artist;
	safe(album_artist, "Unknown Artist", artist, sizeof(artist));
	safe(t->album, "Unknown Album", album, sizeof(album));
	safe(t->title, t->id, title, sizeof(title));
	if (t->number > 0) {
		snprintf(rel, sizeof(rel), "%s/%s/%02d %s.%s", artist, album, t->number, title, ext);
	} else {
		snprintf(rel, sizeof(rel), "%s/%s/%s.%s", artist, album, title, ext);
	}
	snprintf(album_dir, sizeof(album_dir), "%s/%s/%s", dir, artist, album);
	snprintf(path, sizeof(path), "%s/%s", dir, rel);
	snprintf(part, sizeof(part), "%s.part", path);
	mkdirs(album_dir);

	http_stream_t *st = calloc(1, sizeof(*st));
	if (!st) {
		return "msrv_server_error";
	}
	if (!http_stream_open(st, url, OPEN_TIMEOUT)) {
		free(st);
		return "msrv_server_error";
	}
	pthread_mutex_lock(&lock);
	stream = st;
	cur_percent = 0;
	pthread_mutex_unlock(&lock);

	const char *error = NULL;
	long long done = 0;
	long long want = st->content_length > 0 ? st->content_length : 0;
	FILE *f = fopen(part, "wb");
	char *buf = f ? malloc(CHUNK) : NULL;
	if (!f || !buf) {
		error = "msrv_card_full";
	} else {
		while (!cancel_running) {
			int n = http_stream_read(st, buf, CHUNK);
			if (n < 0) {
				error = "msrv_server_error";
				break;
			}
			if (n == 0) {
				break;
			}
			if (fwrite(buf, 1, (size_t)n, f) != (size_t)n) {
				fprintf(stderr, "msrvdl: write failed: %s\n", strerror(errno));
				error = "msrv_card_full";
				break;
			}
			done += n;
			if (want > 0) {
				pthread_mutex_lock(&lock);
				cur_percent = (int)(done * 100 / want);
				pthread_mutex_unlock(&lock);
			}
		}
	}
	free(buf);
	if (f && fclose(f) != 0 && !error) {
		error = "msrv_card_full";
	}
	pthread_mutex_lock(&lock);
	stream = NULL;
	pthread_mutex_unlock(&lock);
	http_stream_close(st);
	free(st);

	if (!error && !cancel_running && (done == 0 || (want > 0 && done != want))) {
		error = "msrv_server_error";
	}
	if (error || cancel_running || rename(part, path) != 0) {
		remove(part);
		return error ? error : cancel_running ? NULL : "msrv_card_full";
	}
	write_sidecar(path, tag, t, album_artist);
	fetch_cover(ops, t, album_dir);
	index_add(dir, t->id, rel);
	printf("msrvdl: %s/%s -> %s\n", tag, t->id, rel);
	return NULL;
}

// ---------------------------------------------------------------------------
// The queue
// ---------------------------------------------------------------------------

static const char *run_unit(const unit_t *u) {
	const msrv_ops_t *ops = msrvsync_ops(u->tag);
	if (!ops || !ops->ready()) {
		return "msrv_not_set_up";
	}
	if (u->item.kind == MSRV_ITEM_TRACK) {
		pthread_mutex_lock(&lock);
		cur_track = cur_tracks = 1;
		pthread_mutex_unlock(&lock);
		return download_track(ops, u->tag, &u->item, NULL);
	}
	msrv_list_t kind = u->item.kind == MSRV_ITEM_ALBUM ? MSRV_L_ALBUM_TRACKS : MSRV_L_PLAYLIST_TRACKS;
	// An album's folder is its album artist's; a playlist's tracks go each
	// under its own artist.
	const char *folder_artist = u->item.kind == MSRV_ITEM_ALBUM ? u->item.artist : NULL;
	msrv_item_t *page = malloc(sizeof(*page) * PAGE);
	if (!page) {
		return "msrv_server_error";
	}
	const char *error = NULL;
	int offset = 0, failed = 0;
	bool more = true;
	pthread_mutex_lock(&lock);
	cur_tracks = u->item.kind == MSRV_ITEM_PLAYLIST ? u->item.number : 0;
	pthread_mutex_unlock(&lock);
	while (more && !cancel_running && !error) {
		int count = 0;
		if (!ops->list(kind, u->item.id, offset, PAGE, page, &count, &more)) {
			const char *why = ops->last_error();
			error = why ? why : "msrv_server_error";
			break;
		}
		if (offset == 0 && !more) {
			pthread_mutex_lock(&lock);
			cur_tracks = count;
			pthread_mutex_unlock(&lock);
		}
		for (int i = 0; i < count && !cancel_running; i++) {
			if (page[i].kind != MSRV_ITEM_TRACK) {
				continue;
			}
			pthread_mutex_lock(&lock);
			cur_track = offset + i + 1;
			pthread_mutex_unlock(&lock);
			const char *why = download_track(ops, u->tag, &page[i], folder_artist);
			if (why) {
				// One track that will not come does not stop the album; a card
				// that is full does.
				fprintf(stderr, "msrvdl: %s/%s failed: %s\n", u->tag, page[i].id, why);
				failed++;
				if (strcmp(why, "msrv_card_full") == 0 || strcmp(why, "msrv_no_card") == 0) {
					error = why;
					break;
				}
			}
		}
		offset += count;
		if (count == 0) {
			break;
		}
	}
	free(page);
	if (!error && failed > 0) {
		error = "msrv_download_some_failed";
	}
	return error;
}

static void *dl_main(void *arg) {
	(void)arg;
	thread_be_low_priority("msrv download");
	for (;;) {
		pthread_mutex_lock(&lock);
		while (queued == 0 || !root[0]) {
			pthread_cond_wait(&wake, &lock);
		}
		unit_t u = queue[0];
		running = true;
		cancel_running = false;
		cur_track = cur_tracks = cur_percent = 0;
		pthread_mutex_unlock(&lock);

		const char *error = run_unit(&u);
		bool cancelled = cancel_running;
		printf("msrvdl: \"%s\" %s\n", u.item.title, cancelled ? "cancelled" : error ? error : "done");

		pthread_mutex_lock(&lock);
		running = false;
		cancel_running = false;
		if (queued > 0 && queue[0].seq == u.seq) {
			memmove(&queue[0], &queue[1], sizeof(queue[0]) * (size_t)(queued - 1));
			queued--;
		}
		pthread_mutex_unlock(&lock);
		if (finished_cb && !cancelled) {
			finished_cb(u.item.title, error);
		}
	}
	return NULL;
}

bool msrvdl_enqueue(const char *tag, const msrv_item_t *item) {
	if (!item || item->kind == MSRV_ITEM_ARTIST || !msrvsync_ops(tag)) {
		return false;
	}
	pthread_mutex_lock(&lock);
	bool ok = root[0] && queued < MSRVDL_QUEUE_MAX;
	for (int i = 0; ok && i < queued; i++) {
		if (queue[i].item.kind == item->kind && strcmp(queue[i].item.id, item->id) == 0 &&
			strcmp(queue[i].tag, tag) == 0) {
			ok = false; // already there
		}
	}
	if (ok) {
		unit_t *u = &queue[queued++];
		u->seq = next_seq++;
		snprintf(u->tag, sizeof(u->tag), "%s", tag);
		u->item = *item;
		if (!thread_started) {
			pthread_t thread;
			pthread_attr_t attr;
			pthread_attr_init(&attr);
			pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
			pthread_attr_setstacksize(&attr, 256 * 1024);
			thread_started = pthread_create(&thread, &attr, dl_main, NULL) == 0;
			pthread_attr_destroy(&attr);
		}
		pthread_cond_signal(&wake);
	}
	pthread_mutex_unlock(&lock);
	return ok;
}

int msrvdl_list(msrvdl_entry_t *out, int max) {
	pthread_mutex_lock(&lock);
	int n = 0;
	for (int i = 0; i < queued && n < max; i++, n++) {
		msrvdl_entry_t *e = &out[n];
		memset(e, 0, sizeof(*e));
		e->seq = queue[i].seq;
		snprintf(e->tag, sizeof(e->tag), "%s", queue[i].tag);
		e->kind = queue[i].item.kind;
		snprintf(e->title, sizeof(e->title), "%s", queue[i].item.title);
		if (i == 0 && running) {
			e->running = true;
			e->track = cur_track;
			e->tracks = cur_tracks;
			e->percent = cur_percent;
		}
	}
	pthread_mutex_unlock(&lock);
	return n;
}

void msrvdl_cancel(unsigned seq) {
	pthread_mutex_lock(&lock);
	for (int i = 0; i < queued; i++) {
		if (queue[i].seq != seq) {
			continue;
		}
		if (i == 0 && running) {
			stop_running(); // the thread takes it off when it has stopped
		} else {
			memmove(&queue[i], &queue[i + 1], sizeof(queue[0]) * (size_t)(queued - i - 1));
			queued--;
		}
		break;
	}
	pthread_mutex_unlock(&lock);
}

bool msrvdl_busy(void) {
	pthread_mutex_lock(&lock);
	bool busy = running || (queued > 0 && root[0]);
	pthread_mutex_unlock(&lock);
	return busy;
}
