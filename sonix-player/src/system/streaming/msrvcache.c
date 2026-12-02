#include "msrvcache.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <pthread.h>

#include "src/system/decode/growfile.h"
#include "src/system/net/http.h"
#include "src/system/streaming/streamturn.h"
#include "src/system/core/utils.h"
#include "src/system/core/lang.h"

// Ids are strings and come from several servers (hence one subdirectory per
// tag), the caller names the extension instead of a MIME type, and only FLAC
// and MP3 are played while they grow -- everything else is downloaded whole
// before start returns.

#define FETCH_TIMEOUT_SECS 20
#define FETCH_CHUNK 32768

// Longest extension accepted ("flac", "opus"...), without the dot.
#define EXT_MAX 15

// The cache root, ".../.local/msrv-cache". Each server's tracks live one level
// down, in a directory named after its tag.
static char cache_dir[512];

// The reason a download failed, for the page to show.
//
// Every error exit here records what happened, so that no card, no network and
// a full card do not all reach the page as one "download failed".
static __thread char last_error[192];

const char *msrvcache_last_error(void) { return last_error; }

static void set_error(const char *what) { snprintf(last_error, sizeof(last_error), "%s", what ? what : ""); }

// Registers with the shared turn once, at the first opportunity: from then on
// a podcast episode requested knows how to make a media-server download let
// go, and vice versa.
static void register_abandon_once(void) {
	static bool done;
	if (!done) {
		done = true;
		streamturn_register_abandon(msrvcache_abandon_all);
	}
}

void msrvcache_set_root(const char *sd_root) {
	register_abandon_once();
	if (!sd_root || !*sd_root) {
		cache_dir[0] = '\0';
		return;
	}
	// Bounded so that root + tag + file name always fit the 512-byte paths
	// used below: a path truncated halfway would silently open (or delete)
	// something elsewhere.
	snprintf(cache_dir, sizeof(cache_dir), "%.340s/%s", sd_root, MSRVCACHE_DIR);
}

bool msrvcache_ready(void) { return cache_dir[0] != '\0'; }

// ---------------------------------------------------------------------------
// names
//
// The tag and the id become a directory and a file name, so they are checked
// before they get anywhere near the card: only letters, digits, '_' and '-'.
// No dots (the first dot in a file name is where the id ends), no slashes, no
// "..".
// ---------------------------------------------------------------------------

static bool valid_name(const char *s) {
	if (!s) {
		return false;
	}
	size_t n = 0;
	for (; s[n]; n++) {
		char c = s[n];
		bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
		if (!ok || n >= MSRVCACHE_ID_MAX) {
			return false;
		}
	}
	return n > 0;
}

// Copies the extension into `out` lower-cased and without a leading dot. False
// when it is empty, too long, not plain letters and digits, or one of the names
// this cache uses for its own files (a track saved as ".jpg" would be taken for
// its own cover).
static bool normalize_ext(const char *ext, char out[EXT_MAX + 1]) {
	if (!ext) {
		return false;
	}
	if (*ext == '.') {
		ext++;
	}
	size_t n = 0;
	for (; ext[n]; n++) {
		char c = ext[n];
		if (c >= 'A' && c <= 'Z') {
			c = (char)(c - 'A' + 'a');
		}
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) || n >= EXT_MAX) {
			return false;
		}
		out[n] = c;
	}
	out[n] = '\0';
	if (n == 0) {
		return false;
	}
	static const char *const RESERVED[] = {"jpg", "tags", "tmp", "incompleto"};
	for (size_t i = 0; i < sizeof(RESERVED) / sizeof(RESERVED[0]); i++) {
		if (strcmp(out, RESERVED[i]) == 0) {
			return false;
		}
	}
	return true;
}

// The formats the decoder can play while the file is still growing: only
// dr_flac and dr_mp3 sit on top of growfile.c. Everything else opens the file
// itself and would take a short file for the whole track.
static bool growable(const char *ext) { return strcmp(ext, "flac") == 0 || strcmp(ext, "mp3") == 0; }

static bool tag_dir_path(const char *tag, char *out, size_t size) {
	if (!msrvcache_ready() || !valid_name(tag)) {
		return false;
	}
	snprintf(out, size, "%.400s/%.63s", cache_dir, tag);
	return true;
}

void msrvcache_path(const char *tag, const char *id, const char *ext, char *out, size_t size) {
	if (!out || size == 0) {
		return;
	}
	out[0] = '\0';
	char clean[EXT_MAX + 1];
	if (!msrvcache_ready() || !valid_name(tag) || !valid_name(id) || !normalize_ext(ext, clean)) {
		return;
	}
	snprintf(out, size, "%.360s/%.63s/%.63s.%s", cache_dir, tag, id, clean);
}

// Path of the marker that says a download is incomplete. While a track is
// coming down an empty marker sits next to it, removed only when the download
// finishes. The track is written straight to its final name (the decoder opens
// it while it grows, and a rename partway would swap the file under it), so
// completeness has to be recorded somewhere else.
static void marker_path(const char *path, char *out, size_t size) { snprintf(out, size, "%.500s.incompleto", path); }

// The part of a cache path that every file of one track shares: the directory
// plus the id plus the dot, "<root>/<tag>/<id>.". The track, its .tags and its
// .jpg all start with it, and -- thanks to the dot -- no other track's files
// do (id "12" would otherwise claim "123.flac" too).
static void stem_of(const char *path, char *out, size_t size) {
	snprintf(out, size, "%s", path);
	char *slash = strrchr(out, '/');
	char *dot = strchr(slash ? slash + 1 : out, '.');
	if (dot) {
		dot[1] = '\0';
	}
}

bool msrvcache_has(const char *tag, const char *id, const char *ext, char *out, size_t size) {
	char path[512];
	msrvcache_path(tag, id, ext, path, sizeof(path));
	if (!path[0]) {
		return false;
	}

	char marker[544];
	marker_path(path, marker, sizeof(marker));
	struct stat unused;
	if (stat(marker, &unused) == 0) {
		return false; // interrupted: download it again
	}

	struct stat st;
	if (stat(path, &st) != 0 || st.st_size == 0) {
		return false;
	}
	if (out && size) {
		snprintf(out, size, "%s", path);
	}
	return true;
}

bool msrvcache_find(const char *tag, const char *id, char *out, size_t size) {
	if (out && size) {
		out[0] = '\0';
	}
	char dir[512];
	if (!valid_name(id) || !tag_dir_path(tag, dir, sizeof(dir))) {
		return false;
	}

	// The extension is whatever the server sent, so rather than trying a
	// fixed list the directory is read: any "<id>.<ext>" with a single dot is
	// a candidate track (sidecars have two dots, the cover is .jpg).
	DIR *d = opendir(dir);
	if (!d) {
		return false;
	}
	size_t id_len = strlen(id);
	bool found = false;
	struct dirent *e;
	while (!found && (e = readdir(d)) != NULL) {
		if (strncmp(e->d_name, id, id_len) != 0 || e->d_name[id_len] != '.') {
			continue;
		}
		const char *ext = e->d_name + id_len + 1;
		char clean[EXT_MAX + 1];
		if (strchr(ext, '.') || !normalize_ext(ext, clean) || strcmp(clean, ext) != 0) {
			continue;
		}
		found = msrvcache_has(tag, id, ext, out, size);
	}
	closedir(d);
	return found;
}

// mkdir -p down to the tag's directory.
static bool ensure_dir(const char *tag) {
	char path[512];
	if (!tag_dir_path(tag, path, sizeof(path))) {
		return false;
	}
	for (char *p = path + 1; *p; p++) {
		if (*p != '/') {
			continue;
		}
		*p = '\0';
		mkdir(path, 0777);
		*p = '/';
	}
	if (mkdir(path, 0777) != 0 && errno != EEXIST) {
		fprintf(stderr, "msrvcache: cannot create %s: %s\n", path, strerror(errno));
		return false;
	}
	return true;
}

// ---------------------------------------------------------------------------
// walking the cache
//
// Two levels: the root holds one directory per tag, each tag directory holds
// files. Measuring, pruning and clearing all go over every tag at once, since
// the cap is shared.
// ---------------------------------------------------------------------------

// `rel` is the path below the root, "<tag>/<file>".
typedef void (*visit_fn)(const char *path, const char *rel, const struct stat *st, void *user);

static void walk(visit_fn fn, void *user) {
	if (!msrvcache_ready()) {
		return;
	}
	DIR *root = opendir(cache_dir);
	if (!root) {
		return;
	}
	struct dirent *t;
	while ((t = readdir(root)) != NULL) {
		if (t->d_name[0] == '.' || !valid_name(t->d_name)) {
			continue;
		}
		char dir[512];
		snprintf(dir, sizeof(dir), "%.400s/%.63s", cache_dir, t->d_name);
		DIR *d = opendir(dir);
		if (!d) {
			continue; // a stray file in the root, not a tag
		}
		struct dirent *e;
		while ((e = readdir(d)) != NULL) {
			if (e->d_name[0] == '.') {
				continue;
			}
			char path[640];
			if ((size_t)snprintf(path, sizeof(path), "%s/%s", dir, e->d_name) >= sizeof(path)) {
				continue;
			}
			struct stat st;
			if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
				continue;
			}
			fn(path, path + strlen(cache_dir) + 1, &st, user);
		}
		closedir(d);
	}
	closedir(root);
}

// Removes the tag directories left empty. rmdir() refuses a directory that
// still holds something, which is exactly the check wanted.
static void remove_empty_tag_dirs(void) {
	DIR *root = opendir(cache_dir);
	if (!root) {
		return;
	}
	struct dirent *t;
	while ((t = readdir(root)) != NULL) {
		if (t->d_name[0] == '.' || !valid_name(t->d_name)) {
			continue;
		}
		char dir[512];
		snprintf(dir, sizeof(dir), "%.400s/%.63s", cache_dir, t->d_name);
		rmdir(dir);
	}
	closedir(root);
}

// ---------------------------------------------------------------------------
// measuring and pruning
// ---------------------------------------------------------------------------

typedef struct {
	char rel[192]; // "<tag>/<file>"
	long size;
	long atime; // last access: what tells which tracks are actually listened to
} entry_t;

typedef struct {
	entry_t *out;
	int max;
	int count;
	long total;
} scan_t;

static void scan_visit(const char *path, const char *rel, const struct stat *st, void *user) {
	scan_t *s = user;
	s->total += (long)st->st_size;

	// What is coming down right now is not prunable, nor are its sidecar
	// files: "<id>.flac", "<id>.flac.tags" and "<id>.jpg" all share the stem
	// "<id>.", and all are spared while "<id>.flac" grows.
	//
	// Without this, a hi-res album (two or three tracks and the cache ceiling
	// is already reached) had each new download delete the file that was
	// playing.
	char stem[640];
	stem_of(path, stem, sizeof(stem));
	if (growfile_prefix_is_growing(stem)) {
		return;
	}
	if (s->out && s->count < s->max && strlen(rel) < sizeof(s->out[0].rel)) {
		snprintf(s->out[s->count].rel, sizeof(s->out[0].rel), "%s", rel);
		s->out[s->count].size = (long)st->st_size;
		s->out[s->count].atime = (long)st->st_atime;
		s->count++;
	}
}

static int scan(entry_t *out, int max, long *total_out) {
	scan_t s = {out, max, 0, 0};
	walk(scan_visit, &s);
	if (total_out) {
		*total_out = s.total;
	}
	return s.count;
}

long msrvcache_bytes(void) {
	long total = 0;
	scan(NULL, 0, &total);
	return total;
}

#define PRUNE_MAX_ENTRIES 512

// Drops the least listened to until the cache fits again, whichever server
// they came from. Ordered by last access, not creation: an album downloaded a
// month ago but replayed yesterday should stay, one downloaded yesterday and
// never replayed can go.
static void prune(long keep_room_for) {
	// Borrowed for the length of the pass and given straight back: this runs
	// only when a download is about to start, so a hundred kilobytes are not
	// worth holding for the life of the player.
	entry_t *entries = malloc(sizeof(*entries) * PRUNE_MAX_ENTRIES);
	if (!entries) {
		return; // nothing is deleted, and the ceiling is checked again next time
	}

	long total = 0;
	int count = scan(entries, PRUNE_MAX_ENTRIES, &total);
	if (total + keep_room_for <= MSRVCACHE_MAX_BYTES) {
		free(entries);
		return;
	}

	// Selection sort: at most 512 entries, and only occasionally.
	for (int i = 0; i < count; i++) {
		int oldest = i;
		for (int k = i + 1; k < count; k++) {
			if (entries[k].atime < entries[oldest].atime) {
				oldest = k;
			}
		}
		entry_t tmp = entries[i];
		entries[i] = entries[oldest];
		entries[oldest] = tmp;
	}

	for (int i = 0; i < count && total + keep_room_for > MSRVCACHE_MAX_BYTES; i++) {
		char path[640];
		snprintf(path, sizeof(path), "%.400s/%.191s", cache_dir, entries[i].rel);
		if (remove(path) == 0) {
			total -= entries[i].size;
			printf("msrvcache: removed %s (%ld KB)\n", entries[i].rel, entries[i].size / 1024);
		}
	}

	free(entries);
}

static bool is_recent_stem(const char *stem);

// The tracks the queue still has ahead, which the periodic clear must not
// touch.
static pthread_mutex_t protected_lock = PTHREAD_MUTEX_INITIALIZER;
static char protected_paths[MSRVCACHE_PROTECTED_MAX][512];
static int protected_count;

void msrvcache_set_protected(const char *const *paths, int count) {
	pthread_mutex_lock(&protected_lock);
	protected_count = 0;
	for (int i = 0; i < count && protected_count < MSRVCACHE_PROTECTED_MAX; i++) {
		if (paths[i] && paths[i][0]) {
			snprintf(protected_paths[protected_count++], sizeof(protected_paths[0]), "%s", paths[i]);
		}
	}
	pthread_mutex_unlock(&protected_lock);
}

// True when `stem` (see stem_of) belongs to one of the protected tracks, that
// is, the file being looked at is that track or one of its sidecars.
static bool is_protected_stem(const char *stem) {
	size_t len = strlen(stem);
	pthread_mutex_lock(&protected_lock);
	bool match = false;
	for (int i = 0; i < protected_count && !match; i++) {
		match = strncmp(protected_paths[i], stem, len) == 0;
	}
	pthread_mutex_unlock(&protected_lock);
	return match;
}

typedef struct {
	bool keep_playing;
	int removed;
} clear_t;

static void clear_visit(const char *path, const char *rel, const struct stat *st, void *user) {
	(void)rel;
	(void)st;
	clear_t *c = user;
	if (c->keep_playing) {
		char stem[640];
		stem_of(path, stem, sizeof(stem));
		if (growfile_prefix_is_growing(stem) || is_protected_stem(stem) || is_recent_stem(stem)) {
			return;
		}
	}
	if (remove(path) == 0) {
		c->removed++;
	}
}

// `keep_playing` spares what is coming down right now, what the queue still
// expects and what was just downloaded (and their sidecar files). The periodic
// clear needs it because it happens while something is playing; a clear the
// user asked for takes everything.
static void clear_files(bool keep_playing) {
	if (!msrvcache_ready()) {
		return;
	}
	clear_t c = {keep_playing, 0};
	walk(clear_visit, &c);
	remove_empty_tag_dirs();
	printf("msrvcache: cleared (%d files)\n", c.removed);
}

void msrvcache_clear(void) { clear_files(false); }

// ---------------------------------------------------------------------------
// the periodic clear
//
// The cache is a waypoint, not a library. Keeping everything ever listened to
// fills the user's card with files they did not put there and will never see
// (it lives in a hidden directory), and the one-gigabyte ceiling alone is not
// enough: it is reached and then stays reached.
//
// So there are two moments: every MSRVCACHE_CLEAR_EVERY tracks started, and
// at program exit (which on this device means shutdown or restart). Whatever
// is coming down at that moment is spared, otherwise the clear would delete
// the track being played.
// ---------------------------------------------------------------------------

static int played_since_clear;

// Ring of the most recently downloaded tracks. Deliberately small: it is a
// safety net for the window between "the file exists" and "the queue knows
// about it", not a second cache.
#define RECENT_MAX 8
static pthread_mutex_t recent_lock = PTHREAD_MUTEX_INITIALIZER;
static char recent_paths[RECENT_MAX][512];
static int recent_next;

static bool is_recent_stem(const char *stem) {
	size_t len = strlen(stem);
	pthread_mutex_lock(&recent_lock);
	bool match = false;
	for (int i = 0; i < RECENT_MAX && !match; i++) {
		match = recent_paths[i][0] && strncmp(recent_paths[i], stem, len) == 0;
	}
	pthread_mutex_unlock(&recent_lock);
	return match;
}

void msrvcache_note_played(const char *path) {
	if (!msrvcache_ready()) {
		return;
	}

	if (path && path[0]) {
		pthread_mutex_lock(&recent_lock);
		snprintf(recent_paths[recent_next], sizeof(recent_paths[0]), "%s", path);
		recent_next = (recent_next + 1) % RECENT_MAX;
		pthread_mutex_unlock(&recent_lock);
	}

	played_since_clear++;
	if (played_since_clear < MSRVCACHE_CLEAR_EVERY) {
		return;
	}
	played_since_clear = 0;
	printf("msrvcache: %d tracks since the last sweep, cleaning up\n", MSRVCACHE_CLEAR_EVERY);
	clear_files(true);
}

void msrvcache_clear_on_exit(void) {
	if (!msrvcache_ready()) {
		return;
	}
	printf("msrvcache: shutting down, clearing the cache\n");
	clear_files(false);
}

// Reads one key back out of the tags sidecar. Returns false when it is absent.
static bool read_tag(const char *path, const char *key, char *out, size_t size) {
	if (!out || size == 0) {
		return false;
	}
	out[0] = '\0';

	char tags[544];
	snprintf(tags, sizeof(tags), "%.500s.tags", path);
	FILE *f = fopen(tags, "r");
	if (!f) {
		return false;
	}

	size_t key_len = strlen(key);
	char line[512];
	bool found = false;
	while (!found && fgets(line, sizeof(line), f)) {
		if (strncmp(line, key, key_len) != 0 || line[key_len] != '=') {
			continue;
		}
		char *value = line + key_len + 1;
		char *end = value + strlen(value);
		while (end > value && (end[-1] == '\n' || end[-1] == '\r')) {
			*--end = '\0';
		}
		snprintf(out, size, "%s", value);
		found = out[0] != '\0';
	}
	fclose(f);
	return found;
}

bool msrvcache_album_id(const char *path, char *out, size_t size) {
	if (!msrvcache_owns(path)) {
		if (out && size) {
			out[0] = '\0';
		}
		return false;
	}
	return read_tag(path, "album_id", out, size);
}

// The tag and id from the local path: "<root>/<tag>/<id>.<ext>". Nothing is
// looked up, the path says it all.
bool msrvcache_track_of(const char *path, char *tag, size_t tag_size, char *id, size_t id_size) {
	if (tag && tag_size) {
		tag[0] = '\0';
	}
	if (id && id_size) {
		id[0] = '\0';
	}
	if (!msrvcache_owns(path)) {
		return false;
	}

	const char *rel = path + strlen(cache_dir);
	if (*rel != '/') {
		return false;
	}
	rel++;
	const char *slash = strchr(rel, '/');
	if (!slash || strchr(slash + 1, '/')) {
		return false; // not exactly <tag>/<file>
	}
	const char *file = slash + 1;
	const char *dot = strchr(file, '.');
	if (!dot) {
		return false;
	}

	char t[MSRVCACHE_ID_MAX + 1];
	char i[MSRVCACHE_ID_MAX + 1];
	size_t tag_len = (size_t)(slash - rel);
	size_t id_len = (size_t)(dot - file);
	if (tag_len == 0 || tag_len > MSRVCACHE_ID_MAX || id_len == 0 || id_len > MSRVCACHE_ID_MAX) {
		return false;
	}
	memcpy(t, rel, tag_len);
	t[tag_len] = '\0';
	memcpy(i, file, id_len);
	i[id_len] = '\0';
	if (!valid_name(t) || !valid_name(i)) {
		return false;
	}
	// Refuse rather than truncate: a cut id names a different item.
	if ((tag && tag_len >= tag_size) || (id && id_len >= id_size)) {
		return false;
	}
	if (tag && tag_size) {
		memcpy(tag, t, tag_len + 1);
	}
	if (id && id_size) {
		memcpy(id, i, id_len + 1);
	}
	return true;
}

// ---------------------------------------------------------------------------
// downloading
//
// A track is written straight to its final name, not to a temporary renamed at
// the end: the decoder opens it while it grows, and a rename partway would
// swap the file under it. Completeness is recorded by an empty marker
// alongside, removed only once everything has arrived.
// ---------------------------------------------------------------------------

typedef struct {
	char tag[MSRVCACHE_ID_MAX + 1];
	char id[MSRVCACHE_ID_MAX + 1];
	char path[512];
	char marker[544];
	http_stream_t stream;
	FILE *f;
	long done;
	long total;
	unsigned generation;
} download_t;

// Changing track bumps this counter; threads downloading something else notice
// at the next chunk and stop, so the bandwidth goes to what is playing now.
static unsigned generation = 1;
static pthread_mutex_t gen_lock = PTHREAD_MUTEX_INITIALIZER;

// ---------------------------------------------------------------------------
// one download at a time
//
// The turn belongs to the device, which has one network and one card to share
// with podcasts as well, so it lives in streamturn.c. The full

// reasoning is there.
// ---------------------------------------------------------------------------

static void busy_acquire(void) { streamturn_acquire(); }
static void busy_release(void) { streamturn_release(); }

static void (*slow_start_cb)(int seconds);

void msrvcache_set_slow_start_cb(void (*cb)(int seconds)) { slow_start_cb = cb; }

void msrvcache_wait_idle(void) { streamturn_wait_idle(); }

// The in-progress download's stream, so another thread can jolt it awake. Only
// one runs at a time (the rule above), so a single pointer suffices. Guarded by
// its own lock and cleared before download_end frees the memory, so the wake
// never lands on a dead object.
static pthread_mutex_t active_lock = PTHREAD_MUTEX_INITIALIZER;
static http_stream_t *active_stream;

// Tag and id of the track coming down right now (empty = none). "Is this track
// already downloading?" is answered from here, by id, not from growfile by
// path: comparing the queue's path with the announced one has proved fragile
// on the device, and the id cannot be wrong.
static char active_tag[MSRVCACHE_ID_MAX + 1];
static char active_id[MSRVCACHE_ID_MAX + 1];

bool msrvcache_downloading(char *tag, size_t tag_size, char *id, size_t id_size) {
	pthread_mutex_lock(&active_lock);
	bool busy = active_id[0] != '\0';
	if (tag && tag_size) {
		snprintf(tag, tag_size, "%s", busy ? active_tag : "");
	}
	if (id && id_size) {
		snprintf(id, id_size, "%s", busy ? active_id : "");
	}
	pthread_mutex_unlock(&active_lock);
	return busy;
}

static void set_active(const download_t *d) {
	pthread_mutex_lock(&active_lock);
	snprintf(active_tag, sizeof(active_tag), "%s", d->tag);
	snprintf(active_id, sizeof(active_id), "%s", d->id);
	pthread_mutex_unlock(&active_lock);
}

// See msrvcache.h. A single bool, written by the UI thread and read by the
// power loop: neither can observe half of it.
static volatile bool network_wanted;

void msrvcache_set_network_wanted(bool wanted) { network_wanted = wanted; }
bool msrvcache_network_wanted(void) { return network_wanted; }

void msrvcache_abandon_all(void) {
	pthread_mutex_lock(&gen_lock);
	generation++;
	pthread_mutex_unlock(&gen_lock);

	// On a real network the counter bump alone is not enough: the downloader
	// only notices at the next chunk, and if the socket is idle (Wi-Fi
	// breathing, a slow server) the next chunk arrives after the receive
	// timeout, twenty seconds. For all that time the abandoned download holds
	// the turn and the track the user just asked for cannot start.
	//
	// The wake is the same one the radio uses: shut the socket down under the
	// blocked recv(), which returns at once, and the download loop sees the
	// changed counter and releases the turn immediately.
	pthread_mutex_lock(&active_lock);
	if (active_stream) {
		http_stream_wake(active_stream);
	}
	pthread_mutex_unlock(&active_lock);
}

static unsigned current_generation(void) {
	pthread_mutex_lock(&gen_lock);
	unsigned value = generation;
	pthread_mutex_unlock(&gen_lock);
	return value;
}

// Stops advertising this track as downloading. Call on every path that exits
// without having downloaded anything: the id is published as soon as the turn
// is taken (see msrvcache_start), so a failed start would leave it lying, and
// whoever believes it waits for a file that is not coming.
static void clear_active(const download_t *d) {
	pthread_mutex_lock(&active_lock);
	if (strcmp(active_tag, d->tag) == 0 && strcmp(active_id, d->id) == 0) {
		active_tag[0] = '\0';
		active_id[0] = '\0';
	}
	pthread_mutex_unlock(&active_lock);
}

// Closes everything and records how it ended for readers of the file. Returns
// the final verdict (a download that looked fine can still turn out short).
static bool download_end(download_t *d, bool ok) {
	// The stream is about to die: take it out of view of whoever might jolt it
	// first, close it second. The other order is a wake on freed memory.
	pthread_mutex_lock(&active_lock);
	if (active_stream == &d->stream) {
		active_stream = NULL;
	}
	pthread_mutex_unlock(&active_lock);
	clear_active(d);

	if (d->f) {
		if (fclose(d->f) != 0) {
			ok = false;
		}
		d->f = NULL;
	}
	http_stream_close(&d->stream);

	// Less arrived than the server promised: this is not a usable file.
	if (ok && d->total > 0 && d->done != d->total) {
		fprintf(stderr, "msrvcache: %s/%s cut short at %ld of %ld bytes\n", d->tag, d->id, d->done, d->total);
		ok = false;
	}
	if (ok && d->done == 0) {
		ok = false;
	}

	growfile_finish(d->path, ok);

	if (ok) {
		remove(d->marker); // complete now
		printf("msrvcache: %s/%s complete (%ld KB)\n", d->tag, d->id, d->done / 1024);
	} else {
		// The marker stays: next time msrvcache_has() says no and the track
		// is downloaded again instead of playing half of it.
		printf("msrvcache: %s/%s not completed\n", d->tag, d->id);
	}

	// Release the turn last, not as soon as the stream is closed: while the
	// marker is still there the track counts as incomplete, so anyone waiting
	// for the turn would start re-downloading what has just finished. This call
	// must stay below the remove().
	busy_release();

	free(d);
	return ok;
}

// Writes until `until` bytes are on disk (or, with until == 0, to the end of
// the stream). Returns false when it went wrong.
static bool download_pump(download_t *d, long until, bool *finished) {
	char buf[FETCH_CHUNK];
	*finished = false;

	while (d->done < until || until == 0) {
		if (current_generation() != d->generation) {
			return false; // something else is playing now
		}

		int n = http_stream_read(&d->stream, buf, (int)sizeof(buf));
		if (n < 0) {
			return false;
		}
		if (n == 0) {
			*finished = true;
			return true;
		}
		if (fwrite(buf, 1, (size_t)n, d->f) != (size_t)n) {
			fprintf(stderr, "msrvcache: write failed (card full?)\n");
			return false;
		}

		// Flush before announcing the progress: without it a reader would go
		// looking on disk for bytes still sitting in the stdio buffer.
		fflush(d->f);
		d->done += n;
		growfile_progress(d->path, d->done);
	}
	return true;
}

// The rest of the download, after playback has started.
static void *download_thread(void *arg) {
	// Background priority, like every other worker: there is one core, and a
	// thread writing to the card at full priority takes it away from the UI.
	thread_be_background("msrv download");

	download_t *d = arg;
	bool finished = false;
	bool ok = download_pump(d, 0, &finished);
	download_end(d, ok && finished);
	return NULL;
}

static double seconds_since(const struct timespec *t0) {
	struct timespec t1;
	clock_gettime(CLOCK_MONOTONIC, &t1);
	return (double)(t1.tv_sec - t0->tv_sec) + (t1.tv_nsec - t0->tv_nsec) / 1e9;
}

// A format the decoder cannot read while it grows: the whole file is fetched
// here, on the caller's thread, and only then handed over. The first chunk is
// still timed, so a long wait can be announced.
static bool download_whole(download_t *d, char *out, size_t size) {
	char path[512];
	snprintf(path, sizeof(path), "%s", d->path);
	unsigned gen = d->generation;

	long probe = STREAM_PROBE;
	if (d->total > 0 && d->total < probe) {
		probe = d->total;
	}
	struct timespec t0;
	clock_gettime(CLOCK_MONOTONIC, &t0);

	bool finished = false;
	bool ok = download_pump(d, probe, &finished);
	if (ok && !finished) {
		double elapsed = seconds_since(&t0);
		// Same third-of-a-second rule as the prebuffer below: a shorter sample
		// is the socket buffer, not the network.
		if (elapsed > 0.3 && d->total > d->done && slow_start_cb) {
			double measured = d->done / elapsed;
			int wait_secs = (int)((d->total - d->done) / measured);
			if (wait_secs >= 2) {
				slow_start_cb(wait_secs);
			}
		}
		ok = download_pump(d, 0, &finished);
	}

	if (!download_end(d, ok && finished)) { // `d` is gone from here on
		set_error(current_generation() != gen ? tr("download_cancelled") : tr("download_interrupted"));
		return false;
	}
	snprintf(out, size, "%s", path);
	return true;
}

bool msrvcache_start(const char *tag, const char *id, const char *url, const char *ext, int duration_secs,
					 long expected_bytes, char *out, size_t size) {
	if (!out || size == 0) {
		return false;
	}
	out[0] = '\0';
	set_error("");

	if (!msrvcache_ready()) {
		fprintf(stderr, "msrvcache: no card to write to\n");
		set_error(tr("download_no_card"));
		return false;
	}
	char clean[EXT_MAX + 1];
	if (!valid_name(tag) || !valid_name(id) || !normalize_ext(ext, clean)) {
		fprintf(stderr, "msrvcache: refusing tag '%s' id '%s' ext '%s'\n", tag ? tag : "", id ? id : "",
				ext ? ext : "");
		set_error(tr("msrv_bad_track"));
		return false;
	}
	if (!url || !*url) {
		set_error(tr("msrv_no_track_address"));
		return false;
	}

	// Already fully downloaded: no network, no wait.
	if (msrvcache_has(tag, id, clean, out, size)) {
		return true;
	}

	if (!ensure_dir(tag)) {
		set_error(tr("cache_folder_failed"));
		return false;
	}

	download_t *d = calloc(1, sizeof(*d));
	if (!d) {
		set_error(tr("out_of_memory"));
		return false;
	}
	snprintf(d->tag, sizeof(d->tag), "%s", tag);
	snprintf(d->id, sizeof(d->id), "%s", id);
	msrvcache_path(tag, id, clean, d->path, sizeof(d->path));
	marker_path(d->path, d->marker, sizeof(d->marker));
	bool grows = growable(clean);

	// This track is already coming down, and it is the one playing.
	//
	// Starting again would reopen the file for writing -- that is, truncate it
	// -- under the decoder reading it. Tapping the same track twice means
	// wanting to hear it, not to restart it, so return the path already in use.
	//
	// Only for a format that can be played while it grows: for the others a
	// half file is useless, so the caller falls through, waits for the turn
	// below and finds the file complete once it gets it.
	if (grows && growfile_is_growing(d->path)) {
		snprintf(out, size, "%.500s", d->path);
		free(d);
		return true;
	}

	// One at a time: if another download is running, wait for the turn.
	//
	// Do not abandon the running one from here, tempting as it is: prefetch
	// also calls this function, for the track after the one playing.
	// Abandoning here would mean reading ahead interrupts the download of the
	// track being played -- the opposite of what is wanted. Abandoning is done
	// by whoever received a user command, which is the page: see
	// streamturn_abandon_all().
	busy_acquire();

	// The download that held the turn may have been this very track: then it
	// is on the card now and there is nothing to fetch.
	if (msrvcache_has(tag, id, clean, out, size)) {
		busy_release();
		free(d);
		return true;
	}

	// Take the generation AFTER the wait: a value read before it would be stale
	// by the time the turn arrives, and a track change that happened during the
	// wait would cancel this download the moment it starts.
	d->generation = current_generation();

	// Publish the track id immediately, not once the connection is up: the
	// connection (DNS, TCP, TLS, request) easily takes a couple of seconds,
	// and until the id is out msrvcache_downloading() answers "idle" for a
	// track that is very much downloading. Callers act on that: the player
	// reports the file as missing, and prefetch abandons the connection being
	// opened for the very track it wants.
	//
	// The stream pointer stays NULL until it really exists: abandoners read it
	// to shut the socket down, and the generation counter alone is enough to
	// stop a download in the meantime.
	set_active(d);

	if (!http_stream_open(&d->stream, url, FETCH_TIMEOUT_SECS)) {
		const char *why = http_last_error();
		fprintf(stderr, "msrvcache: %s/%s does not open%s%s\n", tag, id, why && why[0] ? ": " : "",
				why && why[0] ? why : "");
		set_error(why && why[0] ? why : tr("msrv_cannot_reach_server"));
		clear_active(d);
		busy_release();
		free(d);
		return false;
	}

	d->total = d->stream.content_length;
	prune(d->total > 0 ? d->total : 0);

	// The marker before the file: if power is lost between the two lines, an
	// orphan marker (which does nothing) beats an incomplete file that looks
	// good.
	FILE *marker = fopen(d->marker, "wb");
	if (marker) {
		fclose(marker);
	}

	d->f = fopen(d->path, "wb");
	if (!d->f) {
		fprintf(stderr, "msrvcache: %s does not open for writing: %s\n", d->path, strerror(errno));
		set_error(errno == ENOSPC ? tr("card_full") : tr("card_write_failed"));
		http_stream_close(&d->stream);
		clear_active(d);
		busy_release();
		free(d);
		return false;
	}

	// From here on this is the download in progress, and an abandon must be
	// able to shut its socket down (see msrvcache_abandon_all).
	pthread_mutex_lock(&active_lock);
	active_stream = &d->stream;
	pthread_mutex_unlock(&active_lock);

	// Announced even when it will not be played while growing: the sweep and
	// the prune skip whatever growfile says is being written.
	// The server's length when it gave one; else the caller's estimate, for the
	// decoder's sake only (d->total stays what the server promised).
	growfile_announce(d->path, d->total > 0 ? d->total : expected_bytes);
	if (duration_secs > 0) {
		growfile_announce_duration(d->path, duration_secs);
	}

	if (!grows) {
		return download_whole(d, out, size);
	}

	// --- prebuffer, measured rather than guessed -----------------------------
	//
	// A fixed number cannot work: half a megabyte is twelve seconds of an MP3
	// and not even one of a 24/176.4 track. What matters is not how much has
	// been downloaded but whether the download keeps up with playback.
	//
	// So a first chunk is downloaded and timed, which gives the network rate.
	// With R the rate the track consumes (bytes per second) and M the measured
	// one, starting with H bytes in hand the reserve at time t is
	// H + (M - R)t, and the download finishes at t = (total - H)/M. For the
	// reserve not to run out first:
	//
	//     H >= total * (1 - M/R)
	//
	// If the network is faster than the track (M >= R) a sliver is enough. If
	// it is slower, the formula says exactly how much must be in hand before
	// starting -- and if it is much slower it says "all of it", which is true.
	long want = STREAM_PREBUFFER;
	if (d->total > 0 && d->total < want) {
		want = d->total;
	}

	long probe = want < STREAM_PROBE ? want : STREAM_PROBE;
	struct timespec t0;
	clock_gettime(CLOCK_MONOTONIC, &t0);

	bool finished = false;
	if (!download_pump(d, probe, &finished)) {
		set_error(current_generation() != d->generation ? tr("download_cancelled") : tr("download_interrupted"));
		download_end(d, false);
		return false;
	}

	if (!finished && d->total > 0 && duration_secs > 0) {
		double elapsed = seconds_since(&t0);

		// Under a third of a second the measurement is not a measurement: the
		// first chunk can arrive all at once out of the socket buffer and make
		// the network look ten times faster than it is. Better no figure than
		// a false one; the seconds-based floor below stands on its own.
		double measured = elapsed > 0.3 ? d->done / elapsed : 0.0;
		double required = (double)d->total / duration_secs;

		// The floor: a few seconds of music in hand regardless, even when the
		// network looks very fast. It keeps the network's first hiccup from
		// stopping playback right after it starts.
		if (required > 0) {
			long floor_bytes = (long)(required * STREAM_HEAD_SECS);
			if (floor_bytes > want) {
				want = floor_bytes;
			}
			if (want > d->total) {
				want = d->total;
			}
		}

		if (measured > 0 && required > 0) {
			// A fifth of margin: a measurement over one chunk is noisy, and a
			// wobbling network must not start a track that will stall at once.
			double head = (double)d->total * (1.0 - measured / (required * 1.2));

			// Capped, though. Without a cap, on a network slower than the
			// track this formula asks for nearly the whole file -- minutes of
			// waiting before the first note. The refill in audio.c makes
			// "never stall" unnecessary: start with little and, if the network
			// cannot keep up, pause briefly to build a reserve.
			double cap = required * STREAM_HEAD_MAX_SECS;
			if (head > cap) {
				head = cap;
			}
			if (head > want) {
				want = (long)head;
			}
			if (want > d->total) {
				want = d->total;
			}
			printf("msrvcache: %s/%s needs %.0f KB/s, the network gives %.0f -> starting with %ld KB of %ld\n", tag,
				   id, required / 1024, measured / 1024, want / 1024, d->total / 1024);

			// If the wait is measured in seconds, tell the user.
			int wait_secs = (int)((want - d->done) / measured);
			if (wait_secs >= 2 && slow_start_cb) {
				slow_start_cb(wait_secs);
			}
		}
	}

	if (!finished && d->done < want && !download_pump(d, want, &finished)) {
		set_error(current_generation() != d->generation ? tr("download_cancelled") : tr("download_interrupted"));
		download_end(d, false);
		return false;
	}

	if (finished) {
		// Short track: all of it is already here.
		snprintf(out, size, "%.500s", d->path);
		if (!download_end(d, true)) {
			out[0] = '\0';
			set_error(tr("download_interrupted"));
			return false;
		}
		return true;
	}

	snprintf(out, size, "%.500s", d->path);

	// Both numbers are taken before starting the thread: from that moment `d`
	// belongs to it, and a short file can finish downloading and free it before
	// any line below could read them.
	long started_done = d->done;
	long started_total = d->total;

	pthread_t thread;
	if (pthread_create(&thread, NULL, download_thread, d) != 0) {
		set_error(tr("cannot_start_the_download"));
		download_end(d, false); // also releases the turn
		out[0] = '\0';
		return false;
	}
	pthread_detach(thread);

	printf("msrvcache: %s/%s starts at %ld KB of %ld KB\n", tag, id, started_done / 1024,
		   started_total > 0 ? started_total / 1024 : 0);
	return true;
}

// ---------------------------------------------------------------------------
// sidecar files: what the server knows and the audio file may not
// ---------------------------------------------------------------------------

const char *msrvcache_dir(void) { return cache_dir[0] ? cache_dir : NULL; }

// Under the root and not merely sharing its prefix: ".../msrv-cache2/x" is not
// ours.
bool msrvcache_owns(const char *path) {
	if (!path || !cache_dir[0]) {
		return false;
	}
	size_t len = strlen(cache_dir);
	return strncmp(path, cache_dir, len) == 0 && (path[len] == '/' || path[len] == '\0');
}

void msrvcache_write_sidecars(const char *tag, const char *id, const char *ext, const char *title, const char *artist,
							  const char *album, const char *album_id, int track_number, const char *cover_url) {
	char path[512];
	msrvcache_path(tag, id, ext, path, sizeof(path));
	if (!path[0] || !ensure_dir(tag)) {
		return;
	}

	char tags[544];
	snprintf(tags, sizeof(tags), "%.500s.tags", path);

	// Atomic write: a temporary file first, then rename(). fopen(.., "w")
	// straight onto the .tags truncates it to zero before writing, and anyone
	// reading the metadata at that instant -- device_state at track start,
	// from another thread -- sees an empty file and falls back to the file
	// name. A rename within the same filesystem is indivisible: either the old
	// file or the new one is seen, never a half-written one.
	char tags_tmp[560];
	snprintf(tags_tmp, sizeof(tags_tmp), "%s.tmp", tags);
	FILE *f = fopen(tags_tmp, "w");
	if (f) {
		// Deliberately dumb format: one line per field, key and value
		// separated by an equals sign. metadata.c reads it back in thirty
		// lines and a human can read it without tools.
		fprintf(f, "title=%s\n", title ? title : "");
		fprintf(f, "artist=%s\n", artist ? artist : "");
		fprintf(f, "album=%s\n", album ? album : "");
		// The album id is not a tag and is never displayed: it is what "show
		// album" in the player needs to know which server album to open. The
		// name is not enough, since different albums share a title.
		fprintf(f, "album_id=%s\n", album_id ? album_id : "");
		fprintf(f, "track=%d\n", track_number);
		fclose(f);
		if (rename(tags_tmp, tags) != 0) {
			remove(tags_tmp);
		}
	}

	if (!cover_url || !*cover_url) {
		return;
	}

	// The cover takes the track's name: the cover loader already looks for
	// "<track name>.jpg" next to the file, so it needs no extra rule.
	char cover[544];
	const char *dot = strrchr(path, '.');
	snprintf(cover, sizeof(cover), "%.*s.jpg", dot ? (int)(dot - path) : (int)strlen(path), path);

	struct stat st;
	if (stat(cover, &st) == 0 && st.st_size > 0) {
		return; // already downloaded
	}

	char *body = NULL;
	size_t len = 0;
	if (!http_get(cover_url, &body, &len, 4 * 1024 * 1024, FETCH_TIMEOUT_SECS) || !body) {
		return;
	}

	FILE *img = fopen(cover, "wb");
	if (img) {
		fwrite(body, 1, len, img);
		fclose(img);
	}
	free(body);
}
