#define _GNU_SOURCE 1 // nftw

#include "abs.h"

#include "src/system/core/config.h"
#include "src/system/core/json.h"
#include "src/system/core/utils.h"
#include "src/system/library/audiobookdb.h"
#include "src/system/net/http.h"
#include "src/system/net/wifi.h"
#include "src/system/streaming/podcastdl.h" // podcastdl_safe_name: FAT-safe names

#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <ftw.h>
#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define TIMEOUT 15
#define PROBE_TIMEOUT 3
// The login answer carries every place the account ever had (67 KB for 148
// books on the test server); a library page of 50 is ~65 KB, a book with 58
// files ~180 KB.
#define BODY_MAX (4 * 1024 * 1024)
#define BASE_TTL_SECS 300
#define TOKEN_MAX 1024

#define DL_TIMEOUT_SECS 20
#define DL_CHUNK 32768
#define STAGE_FOLDER ".abs-dl"

// ---------------------------------------------------------------------------
// The session file (see jellyfin.c: written whole, through a temporary file)
// ---------------------------------------------------------------------------

typedef struct {
	char server[160];
	char tailnet[160];
	char user[96];
	char user_id[ABS_ID_MAX];
	char access[TOKEN_MAX];
	char refresh[TOKEN_MAX];
	char library[ABS_ID_MAX];
	char library_name[96];
	int libraries; // book libraries the account had at sign-in
} session_t;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t refresh_lock = PTHREAD_MUTEX_INITIALIZER;
static session_t S;
static char base[200];
static time_t base_at;
static char card_root[512];
static int requests_in_flight;
static __thread const char *last_err;

const char *abs_last_error(void) { return last_err; }

static void data_path(char *out, size_t size, const char *name) {
	const char *cfg = config_path();
	const char *slash = cfg ? strrchr(cfg, '/') : NULL;
	if (slash) {
		snprintf(out, size, "%.*s/%s", (int)(slash - cfg), cfg, name);
	} else {
		snprintf(out, size, "%s", name);
	}
}

#define FIELDS(X) X(server) X(tailnet) X(user) X(user_id) X(access) X(refresh) X(library) X(library_name)

static void session_load(void) {
	char path[512];
	data_path(path, sizeof(path), "abs_session.ini");
	FILE *f = fopen(path, "r");
	if (!f) {
		return;
	}
	char line[TOKEN_MAX + 64];
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		char *eq = strstr(line, " = ");
		if (!eq) {
			continue;
		}
		*eq = '\0';
		const char *k = line, *v = eq + 3;
#define LOAD(name)                                                                                                     \
	if (strcmp(k, #name) == 0) {                                                                                       \
		snprintf(S.name, sizeof(S.name), "%s", v);                                                                     \
	}
		FIELDS(LOAD)
#undef LOAD
		if (strcmp(k, "libraries") == 0) {
			S.libraries = atoi(v);
		}
	}
	fclose(f);
}

// Caller holds the lock.
static void session_save(void) {
	char path[512], tmp[520];
	data_path(path, sizeof(path), "abs_session.ini");
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE *f = fopen(tmp, "w");
	if (!f) {
		return;
	}
#define SAVE(name) fprintf(f, "%s = %s\n", #name, S.name);
	FIELDS(SAVE)
#undef SAVE
	fprintf(f, "libraries = %d\n", S.libraries);
	if (fclose(f) == 0) {
		rename(tmp, path);
	} else {
		remove(tmp);
	}
}

static void signed_out_locked(void) {
	S.access[0] = S.refresh[0] = '\0';
	session_save();
}

// ---------------------------------------------------------------------------
// The places seen and the places still to send: abs_sync.tsv
//
//   seen\t<id>\t<lastUpdate>
//   unsent\t<id>\t<current>\t<duration>\t<finished>\t<known lastUpdate>
// ---------------------------------------------------------------------------

#define SEEN_MAX 256
#define UNSENT_MAX 16

typedef struct {
	char id[ABS_ID_MAX];
	long long last;
} seen_t;

typedef struct {
	char id[ABS_ID_MAX];
	double current, duration;
	bool finished;
	bool now;
	bool again;		 // sent before and not taken: check the server first
	long long known; // the lastUpdate this player knew when it was kept
} place_t;

static seen_t seen[SEEN_MAX];
static int seen_count;
static place_t unsent[UNSENT_MAX];
static int unsent_count;
static bool sync_dirty;
static time_t sync_saved_at;

// Under the lock.
static void sync_save(bool now) {
	if (!sync_dirty || (!now && time(NULL) - sync_saved_at < 60)) {
		return;
	}
	char path[512], tmp[520];
	data_path(path, sizeof(path), "abs_sync.tsv");
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE *f = fopen(tmp, "w");
	if (!f) {
		return;
	}
	for (int i = 0; i < seen_count; i++) {
		fprintf(f, "seen\t%s\t%lld\n", seen[i].id, seen[i].last);
	}
	for (int i = 0; i < unsent_count; i++) {
		fprintf(f, "unsent\t%s\t%.2f\t%.2f\t%d\t%lld\n", unsent[i].id, unsent[i].current, unsent[i].duration,
				unsent[i].finished ? 1 : 0, unsent[i].known);
	}
	if (fclose(f) == 0) {
		rename(tmp, path);
	} else {
		remove(tmp);
	}
	sync_dirty = false;
	sync_saved_at = time(NULL);
}

static void sync_load(void) {
	char path[512];
	data_path(path, sizeof(path), "abs_sync.tsv");
	FILE *f = fopen(path, "r");
	if (!f) {
		return;
	}
	char line[256];
	while (fgets(line, sizeof(line), f)) {
		char id[ABS_ID_MAX];
		long long last;
		double cur, dur;
		int fin;
		if (seen_count < SEEN_MAX && sscanf(line, "seen\t%63[^\t]\t%lld", id, &last) == 2) {
			snprintf(seen[seen_count].id, sizeof(seen[0].id), "%s", id);
			seen[seen_count++].last = last;
		} else if (unsent_count < UNSENT_MAX &&
				   sscanf(line, "unsent\t%63[^\t]\t%lf\t%lf\t%d\t%lld", id, &cur, &dur, &fin, &last) == 5) {
			place_t *p = &unsent[unsent_count++];
			memset(p, 0, sizeof(*p));
			snprintf(p->id, sizeof(p->id), "%s", id);
			p->current = cur;
			p->duration = dur;
			p->finished = fin != 0;
			p->again = true;
			p->known = last;
		}
	}
	fclose(f);
	if (unsent_count) {
		printf("abs: %d places kept offline, to send\n", unsent_count);
	}
}

static seen_t *seen_find(const char *id) {
	for (int i = 0; i < seen_count; i++) {
		if (strcmp(seen[i].id, id) == 0) {
			return &seen[i];
		}
	}
	return NULL;
}

long long abs_seen(const char *id) {
	pthread_mutex_lock(&lock);
	seen_t *s = seen_find(id);
	long long last = s ? s->last : 0;
	pthread_mutex_unlock(&lock);
	return last;
}

// Under the lock.
static void seen_set_locked(const char *id, long long last) {
	seen_t *s = seen_find(id);
	if (!s) {
		if (seen_count == SEEN_MAX) {
			// The oldest goes. Forgetting one only means the server's place
			// wins the next time that book is opened.
			memmove(&seen[0], &seen[1], sizeof(seen[0]) * (SEEN_MAX - 1));
			seen_count--;
		}
		s = &seen[seen_count++];
		snprintf(s->id, sizeof(s->id), "%s", id);
	}
	if (s->last != last) {
		s->last = last;
		sync_dirty = true;
	}
}

void abs_seen_set(const char *id, long long last) {
	pthread_mutex_lock(&lock);
	seen_set_locked(id, last);
	sync_save(true);
	pthread_mutex_unlock(&lock);
}

// ---------------------------------------------------------------------------
// Requests
// ---------------------------------------------------------------------------

static void normalise(const char *in, char *out, size_t size) {
	while (*in == ' ') {
		in++;
	}
	if (!in[0]) {
		out[0] = '\0';
		return;
	}
	if (strncasecmp(in, "http://", 7) == 0 || strncasecmp(in, "https://", 8) == 0) {
		snprintf(out, size, "%s", in);
	} else {
		snprintf(out, size, "http://%s", in);
	}
	size_t n = strlen(out);
	while (n > 0 && (out[n - 1] == '/' || out[n - 1] == ' ')) {
		out[--n] = '\0';
	}
}

static void in_flight(int delta) {
	pthread_mutex_lock(&lock);
	requests_in_flight += delta;
	pthread_mutex_unlock(&lock);
}

// One request to one base. `extra` are further header lines. True when the
// server answered (any status, in *status); false when nothing came back.
static bool request_at(const char *at, const char *method, const char *path, const char *json_body,
					   const char *token, const char *extra, char **out, int timeout, int *status) {
	char url[1024], headers[TOKEN_MAX + 400];
	snprintf(url, sizeof(url), "%s%s", at, path);
	snprintf(headers, sizeof(headers), "%s%s%sAccept: application/json\r\n%s", token && token[0] ? "Authorization: Bearer " : "",
			 token && token[0] ? token : "", token && token[0] ? "\r\n" : "", extra ? extra : "");
	// A body on every non-GET, if only an empty one: without it http.c sends no
	// Content-Length, which some servers refuse.
	bool write = method && strcmp(method, "GET") != 0;
	const char *b = json_body ? json_body : write ? "" : NULL;
	http_req_t req = {
		.method = method,
		.extra_headers = headers,
		.body = b,
		.content_type = b ? "application/json" : NULL,
		.want_error_body = true,
		.allow_empty_body = true,
	};
	size_t len = 0;
	*status = 0;
	*out = NULL;
	in_flight(1);
	bool ok = http_request(url, &req, out, &len, BODY_MAX, timeout, status);
	in_flight(-1);
	if (!ok) {
		free(*out);
		*out = NULL;
	}
	return ok || *status >= 500;
}

// Does `at` answer as Audiobookshelf?
static bool probe_at(const char *at) {
	char *body = NULL;
	int status = 0;
	if (!request_at(at, "GET", "/status", NULL, NULL, NULL, &body, PROBE_TIMEOUT, &status) || status != 200 ||
		!body) {
		free(body);
		return false;
	}
	json_doc_t doc;
	bool ok = false;
	if (json_parse(body, &doc)) {
		char app[32] = "";
		json_obj_str(&doc, json_root(&doc), "app", app, sizeof(app));
		ok = strcasecmp(app, "audiobookshelf") == 0;
		json_free(&doc);
	}
	free(body);
	return ok;
}

typedef enum { REFRESH_OK, REFRESH_REFUSED, REFRESH_NO_ANSWER } refresh_t;

// Reads the tokens out of a /login or /auth/refresh answer. Under no lock.
static bool take_tokens(const char *body, bool login) {
	json_doc_t doc;
	if (!body || !json_parse(body, &doc)) {
		return false;
	}
	int root = json_root(&doc);
	int user = json_get(&doc, root, "user");
	char *acc = malloc(TOKEN_MAX), *ref = malloc(TOKEN_MAX);
	char uid[ABS_ID_MAX] = "", name[96] = "", lib[ABS_ID_MAX] = "";
	bool ok = false;
	if (acc && ref) {
		acc[0] = ref[0] = '\0';
		json_obj_str(&doc, user, "accessToken", acc, TOKEN_MAX);
		json_obj_str(&doc, user, "refreshToken", ref, TOKEN_MAX);
		json_obj_str(&doc, user, "id", uid, sizeof(uid));
		json_obj_str(&doc, user, "username", name, sizeof(name));
		json_obj_str(&doc, root, "userDefaultLibraryId", lib, sizeof(lib));
		ok = acc[0] != '\0';
	}
	json_free(&doc);
	if (ok) {
		pthread_mutex_lock(&lock);
		snprintf(S.access, sizeof(S.access), "%s", acc);
		if (ref[0]) {
			snprintf(S.refresh, sizeof(S.refresh), "%s", ref);
		}
		if (login) {
			snprintf(S.user_id, sizeof(S.user_id), "%s", uid);
			snprintf(S.user, sizeof(S.user), "%s", name);
			// The default library, for abs_login() to check it is a book one.
			snprintf(S.library, sizeof(S.library), "%s", lib);
			S.library_name[0] = '\0';
		}
		session_save();
		pthread_mutex_unlock(&lock);
	}
	free(acc);
	free(ref);
	return ok;
}

// A new access token in place of `used`, at `at`, unless another thread got
// one already. The refresh token rotates.
static refresh_t refresh_at(const char *at, const char *used) {
	pthread_mutex_lock(&refresh_lock);
	char *ref = malloc(TOKEN_MAX);
	char *hdr = malloc(TOKEN_MAX + 32);
	if (!ref || !hdr) {
		free(ref);
		free(hdr);
		pthread_mutex_unlock(&refresh_lock);
		return REFRESH_NO_ANSWER;
	}
	pthread_mutex_lock(&lock);
	bool already = strcmp(used, S.access) != 0 && S.access[0];
	snprintf(ref, TOKEN_MAX, "%s", S.refresh);
	pthread_mutex_unlock(&lock);
	refresh_t r = REFRESH_OK;
	if (!already) {
		if (!ref[0]) {
			r = REFRESH_REFUSED;
		} else {
			snprintf(hdr, TOKEN_MAX + 32, "x-refresh-token: %s\r\n", ref);
			char *body = NULL;
			int status = 0;
			if (!request_at(at, "POST", "/auth/refresh", "{}", NULL, hdr, &body, TIMEOUT, &status)) {
				r = REFRESH_NO_ANSWER;
			} else if (status == 200 && take_tokens(body, false)) {
				r = REFRESH_OK;
			} else if (status == 401 || status == 403) {
				r = REFRESH_REFUSED;
			} else {
				r = REFRESH_NO_ANSWER;
			}
			free(body);
		}
	}
	free(ref);
	free(hdr);
	pthread_mutex_unlock(&refresh_lock);
	return r;
}

// The away address only counts when it serves this account's library: GET
// /api/libraries/<lib> must answer 200, after one refresh if the token ran
// out. A refusal there signs nobody out -- it may be another server.
static bool same_server_at(const char *at) {
	char lib[ABS_ID_MAX], *tok = malloc(TOKEN_MAX);
	if (!tok) {
		return false;
	}
	pthread_mutex_lock(&lock);
	snprintf(lib, sizeof(lib), "%s", S.library);
	snprintf(tok, TOKEN_MAX, "%s", S.access);
	pthread_mutex_unlock(&lock);
	if (!lib[0] || !tok[0]) {
		free(tok);
		return true; // signing in: nothing to compare yet
	}
	char path[160];
	snprintf(path, sizeof(path), "/api/libraries/%s", lib);
	bool ok = false;
	for (int attempt = 0; attempt < 2; attempt++) {
		char *body = NULL;
		int status = 0;
		bool answered = request_at(at, "GET", path, NULL, tok, NULL, &body, PROBE_TIMEOUT + 2, &status);
		free(body);
		if (answered && status == 200) {
			ok = true;
			break;
		}
		if (!answered || status != 401 || attempt > 0 || refresh_at(at, tok) != REFRESH_OK) {
			break;
		}
		pthread_mutex_lock(&lock);
		snprintf(tok, TOKEN_MAX, "%s", S.access);
		pthread_mutex_unlock(&lock);
	}
	free(tok);
	return ok;
}

static bool pick_base(char *out, size_t size) {
	char server[160], tailnet[160];
	pthread_mutex_lock(&lock);
	if (base[0] && time(NULL) - base_at < BASE_TTL_SECS) {
		snprintf(out, size, "%s", base);
		pthread_mutex_unlock(&lock);
		return true;
	}
	normalise(S.server, server, sizeof(server));
	normalise(S.tailnet, tailnet, sizeof(tailnet));
	pthread_mutex_unlock(&lock);

	const char *tries[2] = {server, tailnet};
	for (int i = 0; i < 2; i++) {
		if (!tries[i][0] || !probe_at(tries[i])) {
			continue;
		}
		if (i == 1 && !same_server_at(tries[i])) {
			fprintf(stderr, "abs: %s does not serve this account's library, skipped\n", tries[i]);
			continue;
		}
		pthread_mutex_lock(&lock);
		snprintf(base, sizeof(base), "%s", tries[i]);
		base_at = time(NULL);
		pthread_mutex_unlock(&lock);
		snprintf(out, size, "%s", tries[i]);
		printf("abs: using %s\n", tries[i]);
		return true;
	}
	last_err = "msrv_unreachable";
	return false;
}

static void drop_base(void) {
	pthread_mutex_lock(&lock);
	base[0] = '\0';
	pthread_mutex_unlock(&lock);
}

// A request with the account's token, wherever the server answers. A 401 is
// met with one refresh and the request again; a refused refresh signs out.
// Returns the status, 0 when nothing answered. *out is the body (free it).
static int request(const char *method, const char *path, const char *json_body, char **out, int timeout) {
	*out = NULL;
	char *tok = malloc(TOKEN_MAX);
	if (!tok) {
		return 0;
	}
	bool refreshed = false;
	int status = 0;
	for (int attempt = 0; attempt < 3; attempt++) {
		char at[200];
		if (!pick_base(at, sizeof(at))) {
			status = 0;
			break;
		}
		pthread_mutex_lock(&lock);
		snprintf(tok, TOKEN_MAX, "%s", S.access);
		pthread_mutex_unlock(&lock);
		if (!tok[0]) {
			last_err = "msrv_signed_out";
			status = 401;
			break;
		}
		char *body = NULL;
		if (!request_at(at, method, path, json_body, tok, NULL, &body, timeout, &status)) {
			drop_base(); // the next try finds the other address, if any
			status = 0;
			continue;
		}
		if (status == 401 && !refreshed) {
			free(body);
			refreshed = true;
			refresh_t r = refresh_at(at, tok);
			if (r == REFRESH_OK) {
				continue;
			}
			if (r == REFRESH_REFUSED) {
				pthread_mutex_lock(&lock);
				signed_out_locked();
				pthread_mutex_unlock(&lock);
				fprintf(stderr, "abs: the server refused the refresh token; sign in again\n");
				last_err = "msrv_signed_out";
				status = 401;
			} else {
				last_err = "msrv_unreachable";
				status = 0;
			}
			break;
		}
		if (status == 401) {
			last_err = "msrv_signed_out";
		} else if (status >= 500) {
			last_err = "msrv_server_error";
		}
		*out = body;
		break;
	}
	if (status == 0 && !last_err) {
		last_err = "msrv_unreachable";
	}
	free(tok);
	return status;
}

static bool get_json(const char *path, char **body, json_doc_t *doc) {
	int status = request("GET", path, NULL, body, TIMEOUT);
	if (status != 200 || !*body || !json_parse(*body, doc)) {
		if (status == 200 || (status >= 400 && status != 401)) {
			last_err = "msrv_server_error";
		}
		free(*body);
		*body = NULL;
		return false;
	}
	return true;
}

// ---------------------------------------------------------------------------
// Setup
// ---------------------------------------------------------------------------

static void push_thread_start(void);

void abs_init(void) {
	pthread_mutex_lock(&lock);
	memset(&S, 0, sizeof(S));
	session_load();
	sync_load();
	pthread_mutex_unlock(&lock);
	push_thread_start();
}

void abs_set_root(const char *root) {
	pthread_mutex_lock(&lock);
	snprintf(card_root, sizeof(card_root), "%s", root ? root : "");
	bool gone = !card_root[0];
	pthread_mutex_unlock(&lock);
	if (gone) {
		abs_download_cancel();
	}
}

void abs_info(abs_info_t *out) {
	memset(out, 0, sizeof(*out));
	pthread_mutex_lock(&lock);
	snprintf(out->server, sizeof(out->server), "%s", S.server);
	snprintf(out->tailnet, sizeof(out->tailnet), "%s", S.tailnet);
	snprintf(out->user, sizeof(out->user), "%s", S.user);
	snprintf(out->library_name, sizeof(out->library_name), "%s", S.library_name);
	out->signed_in = S.access[0] != '\0';
	out->several_libraries = S.libraries > 1;
	pthread_mutex_unlock(&lock);
}

bool abs_ready(void) {
	pthread_mutex_lock(&lock);
	bool ready = S.access[0] && S.library[0] && S.library_name[0];
	pthread_mutex_unlock(&lock);
	return ready;
}

void abs_user_id(char *out, size_t size) {
	pthread_mutex_lock(&lock);
	snprintf(out, size, "%s", S.access[0] ? S.user_id : "");
	pthread_mutex_unlock(&lock);
}

void abs_set_server(const char *server) {
	pthread_mutex_lock(&lock);
	if (strcmp(S.server, server) != 0) {
		snprintf(S.server, sizeof(S.server), "%s", server);
		S.access[0] = S.refresh[0] = '\0';
		S.user[0] = S.user_id[0] = '\0';
		S.library[0] = S.library_name[0] = '\0';
		S.libraries = 0;
		base[0] = '\0';
		session_save();
	}
	pthread_mutex_unlock(&lock);
}

void abs_set_tailnet(const char *tailnet) {
	pthread_mutex_lock(&lock);
	snprintf(S.tailnet, sizeof(S.tailnet), "%s", tailnet);
	base[0] = '\0';
	session_save();
	pthread_mutex_unlock(&lock);
}

bool abs_probe(void) {
	drop_base();
	char at[200];
	return pick_base(at, sizeof(at));
}

static void json_escape(const char *in, char *out, size_t size) {
	size_t o = 0;
	for (; *in && o + 7 < size; in++) {
		unsigned char c = (unsigned char)*in;
		if (c == '"' || c == '\\') {
			out[o++] = '\\';
			out[o++] = (char)c;
		} else if (c < 0x20) {
			o += (size_t)snprintf(out + o, size - o, "\\u%04x", c);
		} else {
			out[o++] = (char)c;
		}
	}
	out[o] = '\0';
}

bool abs_login(const char *user, const char *password) {
	char at[200];
	pthread_mutex_lock(&lock);
	S.library[0] = '\0'; // no away-address check while signing in
	pthread_mutex_unlock(&lock);
	drop_base();
	if (!pick_base(at, sizeof(at))) {
		return false;
	}
	char u[200], p[400], req[700];
	json_escape(user, u, sizeof(u));
	json_escape(password, p, sizeof(p));
	snprintf(req, sizeof(req), "{\"username\":\"%s\",\"password\":\"%s\"}", u, p);
	char *body = NULL;
	int status = 0;
	bool answered = request_at(at, "POST", "/login", req, NULL, "x-return-tokens: true\r\n", &body, TIMEOUT, &status);
	memset(req, 0, sizeof(req));
	memset(p, 0, sizeof(p));
	bool ok = answered && status == 200 && take_tokens(body, true);
	free(body);
	if (!ok) {
		last_err = !answered ? "msrv_unreachable" : status == 401 ? "msrv_wrong_password" : "msrv_sign_in_failed";
		return false;
	}
	printf("abs: signed in\n");

	// The library: the account's default when it holds books, else the first
	// book library.
	abs_library_t libs[ABS_MAX_LIBRARIES];
	int n = abs_libraries(libs, ABS_MAX_LIBRARIES);
	if (n <= 0) {
		last_err = n == 0 ? "abs_no_book_library" : last_err;
		return false;
	}
	pthread_mutex_lock(&lock);
	int pick = 0;
	for (int i = 0; i < n; i++) {
		if (strcmp(libs[i].id, S.library) == 0) {
			pick = i;
		}
	}
	snprintf(S.library, sizeof(S.library), "%s", libs[pick].id);
	snprintf(S.library_name, sizeof(S.library_name), "%s", libs[pick].name);
	S.libraries = n;
	session_save();
	pthread_mutex_unlock(&lock);
	return true;
}

void abs_logout(void) {
	char *body = NULL;
	// Best effort: the tokens go whether the server heard or not.
	if (request("POST", "/logout", NULL, &body, PROBE_TIMEOUT + 2) > 0) {
		free(body);
	}
	pthread_mutex_lock(&lock);
	signed_out_locked();
	S.user[0] = S.user_id[0] = '\0';
	S.library[0] = S.library_name[0] = '\0';
	S.libraries = 0;
	session_save();
	pthread_mutex_unlock(&lock);
}

int abs_libraries(abs_library_t *out, int max) {
	char *body;
	json_doc_t doc;
	if (!get_json("/api/libraries", &body, &doc)) {
		return -1;
	}
	int arr = json_get(&doc, json_root(&doc), "libraries");
	int n = 0;
	for (int i = 0; i < json_len(&doc, arr) && n < max; i++) {
		int it = json_at(&doc, arr, i);
		char type[16] = "";
		json_obj_str(&doc, it, "mediaType", type, sizeof(type));
		if (strcmp(type, "book") != 0) {
			continue; // podcasts are not this page's
		}
		json_obj_str(&doc, it, "id", out[n].id, sizeof(out[n].id));
		json_obj_str(&doc, it, "name", out[n].name, sizeof(out[n].name));
		n++;
	}
	json_free(&doc);
	free(body);
	return n;
}

void abs_set_library(const char *id, const char *name) {
	pthread_mutex_lock(&lock);
	snprintf(S.library, sizeof(S.library), "%s", id ? id : "");
	snprintf(S.library_name, sizeof(S.library_name), "%s", name ? name : "");
	session_save();
	pthread_mutex_unlock(&lock);
}

// ---------------------------------------------------------------------------
// Lists
// ---------------------------------------------------------------------------

static void read_book(const json_doc_t *doc, int it, abs_item_t *m) {
	memset(m, 0, sizeof(*m));
	m->kind = ABS_ITEM_BOOK;
	json_obj_str(doc, it, "id", m->id, sizeof(m->id));
	json_str(doc, json_path(doc, it, "media.metadata.title"), m->title, sizeof(m->title));
	json_str(doc, json_path(doc, it, "media.metadata.authorName"), m->author, sizeof(m->author));
	m->duration = (int)json_double(doc, json_path(doc, it, "media.duration"), 0);
}

static int by_title(const void *a, const void *b) {
	return strcasecmp(((const abs_item_t *)a)->title, ((const abs_item_t *)b)->title);
}

// Base64 then percent-encoding: how Audiobookshelf wants a filter's value.
static void filter_value(const char *id, char *out, size_t size) {
	static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	char b64[128];
	size_t n = strlen(id), o = 0;
	for (size_t i = 0; i < n && o + 5 < sizeof(b64); i += 3) {
		unsigned v = (unsigned)(unsigned char)id[i] << 16;
		if (i + 1 < n) {
			v |= (unsigned)(unsigned char)id[i + 1] << 8;
		}
		if (i + 2 < n) {
			v |= (unsigned char)id[i + 2];
		}
		b64[o++] = B64[(v >> 18) & 63];
		b64[o++] = B64[(v >> 12) & 63];
		b64[o++] = i + 1 < n ? B64[(v >> 6) & 63] : '=';
		b64[o++] = i + 2 < n ? B64[v & 63] : '=';
	}
	b64[o] = '\0';
	http_url_encode(b64, out, size);
}

static bool contains_nocase(const char *hay, const char *needle) {
	size_t n = strlen(needle);
	for (const char *p = hay; *p; p++) {
		size_t i = 0;
		while (i < n && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
			i++;
		}
		if (i == n) {
			return true;
		}
	}
	return n == 0;
}

// Keeps a match: the first `offset` are skipped (pages already shown), then up
// to `limit`; one more says there are more. False when the page is full.
typedef struct {
	int offset, limit, skipped, n;
	abs_item_t *out;
	bool *more;
} search_take_t;

static bool search_take(search_take_t *t, const abs_item_t *m) {
	if (t->skipped < t->offset) {
		t->skipped++;
		return true;
	}
	if (t->n < t->limit) {
		t->out[t->n++] = *m;
		return true;
	}
	*t->more = true;
	return false;
}

#define SEARCH_PAGE 100
#define SEARCH_PAGES_MAX 100 // 10,000 books or series

static bool abs_search(abs_list_t list, const char *lib, const char *q, int offset, int limit, abs_item_t *out,
					   int *count, bool *more) {
	search_take_t t = {offset, limit, 0, 0, out, more};
	char path[400];
	char *body;
	json_doc_t doc;
	if (list == ABS_L_SEARCH_AUTHORS) {
		snprintf(path, sizeof(path), "/api/libraries/%s/authors", lib);
		if (!get_json(path, &body, &doc)) {
			return false;
		}
		int arr = json_get(&doc, json_root(&doc), "authors");
		int all = json_len(&doc, arr);
		abs_item_t *hits = all > 0 ? calloc((size_t)all, sizeof(*hits)) : NULL;
		int found = 0;
		for (int i = 0; hits && i < all; i++) {
			int it = json_at(&doc, arr, i);
			abs_item_t *m = &hits[found];
			m->kind = ABS_ITEM_AUTHOR;
			json_obj_str(&doc, it, "id", m->id, sizeof(m->id));
			json_obj_str(&doc, it, "name", m->title, sizeof(m->title));
			m->count = (int)json_obj_long(&doc, it, "numBooks", 0);
			if (contains_nocase(m->title, q)) {
				found++;
			}
		}
		json_free(&doc);
		free(body);
		if (hits) {
			qsort(hits, (size_t)found, sizeof(*hits), by_title);
		}
		for (int i = 0; i < found && search_take(&t, &hits[i]); i++) {
		}
		free(hits);
		*count = t.n;
		return true;
	}
	bool books = list == ABS_L_SEARCH_BOOKS;
	for (int page = 0; page < SEARCH_PAGES_MAX && !*more; page++) {
		if (books) {
			snprintf(path, sizeof(path), "/api/libraries/%s/items?limit=%d&page=%d&minified=1&sort=media.metadata.title",
					 lib, SEARCH_PAGE, page);
		} else {
			snprintf(path, sizeof(path), "/api/libraries/%s/series?limit=%d&page=%d&minified=1&sort=name", lib,
					 SEARCH_PAGE, page);
		}
		if (!get_json(path, &body, &doc)) {
			return false;
		}
		int root = json_root(&doc);
		int arr = json_get(&doc, root, "results");
		int got = json_len(&doc, arr);
		for (int i = 0; i < got && !*more; i++) {
			int it = json_at(&doc, arr, i);
			abs_item_t m;
			if (books) {
				read_book(&doc, it, &m);
			} else {
				memset(&m, 0, sizeof(m));
				m.kind = ABS_ITEM_SERIES;
				json_obj_str(&doc, it, "id", m.id, sizeof(m.id));
				json_obj_str(&doc, it, "name", m.title, sizeof(m.title));
				m.count = json_len(&doc, json_get(&doc, it, "books"));
			}
			if (contains_nocase(m.title, q) || (books && contains_nocase(m.author, q))) {
				search_take(&t, &m);
			}
		}
		long total = json_obj_long(&doc, root, "total", -1);
		json_free(&doc);
		free(body);
		if (got < SEARCH_PAGE || (total >= 0 && (long)(page + 1) * SEARCH_PAGE >= total)) {
			break;
		}
	}
	*count = t.n;
	return true;
}

bool abs_list(abs_list_t list, const char *arg, int offset, int limit, abs_item_t *out, int *count, bool *more) {
	char lib[ABS_ID_MAX], path[600], filter[200] = "";
	*count = 0;
	*more = false;
	if (limit <= 0) {
		return true;
	}
	pthread_mutex_lock(&lock);
	snprintf(lib, sizeof(lib), "%s", S.library);
	pthread_mutex_unlock(&lock);
	if (!lib[0]) {
		last_err = "msrv_signed_out";
		return false;
	}
	if (list == ABS_L_SEARCH_BOOKS || list == ABS_L_SEARCH_SERIES || list == ABS_L_SEARCH_AUTHORS) {
		return abs_search(list, lib, arg ? arg : "", offset, limit, out, count, more);
	}
	if (arg && arg[0]) {
		filter_value(arg, filter, sizeof(filter));
	}
	int page = offset / limit;
	bool one_page = false;

	switch (list) {
	case ABS_L_CONTINUE:
		snprintf(path, sizeof(path), "/api/libraries/%s/personalized?limit=%d", lib, limit < 50 ? limit : 50);
		one_page = true;
		break;
	case ABS_L_LIBRARY:
		snprintf(path, sizeof(path), "/api/libraries/%s/items?limit=%d&page=%d&minified=1&sort=media.metadata.title",
				 lib, limit, page);
		break;
	case ABS_L_SERIES:
		snprintf(path, sizeof(path), "/api/libraries/%s/series?limit=%d&page=%d&minified=1&sort=name", lib, limit,
				 page);
		break;
	case ABS_L_AUTHORS:
		// All at once (the server pages nothing here), sorted here and
		// handed out a page at a time.
		snprintf(path, sizeof(path), "/api/libraries/%s/authors", lib);
		break;
	case ABS_L_SERIES_BOOKS:
		// No sort: the series' own order.
		snprintf(path, sizeof(path), "/api/libraries/%s/items?limit=%d&page=%d&minified=1&filter=series.%s", lib,
				 limit, page, filter);
		break;
	case ABS_L_SEARCH_BOOKS:
	case ABS_L_SEARCH_SERIES:
	case ABS_L_SEARCH_AUTHORS:
		return false; // answered above
	case ABS_L_AUTHOR_BOOKS:
		snprintf(path, sizeof(path),
				 "/api/libraries/%s/items?limit=%d&page=%d&minified=1&sort=media.metadata.title&filter=authors.%s", lib,
				 limit, page, filter);
		break;
	}
	if (one_page && offset > 0) {
		return true;
	}

	char *body;
	json_doc_t doc;
	if (!get_json(path, &body, &doc)) {
		return false;
	}
	int root = json_root(&doc);
	int n = 0;
	if (list == ABS_L_CONTINUE) {
		for (int s = 0; s < json_len(&doc, root); s++) {
			int shelf = json_at(&doc, root, s);
			char id[48] = "";
			json_obj_str(&doc, shelf, "id", id, sizeof(id));
			if (strcmp(id, "continue-listening") != 0) {
				continue;
			}
			int ents = json_get(&doc, shelf, "entities");
			for (int i = 0; i < json_len(&doc, ents) && n < limit; i++) {
				read_book(&doc, json_at(&doc, ents, i), &out[n++]);
			}
		}
	} else if (list == ABS_L_AUTHORS) {
		int arr = json_get(&doc, root, "authors");
		int all = json_len(&doc, arr);
		if (all > 2000) {
			all = 2000;
		}
		abs_item_t *every = all > 0 ? calloc((size_t)all, sizeof(*every)) : NULL;
		for (int i = 0; every && i < all; i++) {
			int it = json_at(&doc, arr, i);
			every[i].kind = ABS_ITEM_AUTHOR;
			json_obj_str(&doc, it, "id", every[i].id, sizeof(every[i].id));
			json_obj_str(&doc, it, "name", every[i].title, sizeof(every[i].title));
			every[i].count = (int)json_obj_long(&doc, it, "numBooks", 0);
		}
		if (every) {
			qsort(every, (size_t)all, sizeof(*every), by_title);
			for (int i = offset; i < all && n < limit; i++) {
				out[n++] = every[i];
			}
			*more = offset + n < all;
		}
		free(every);
	} else {
		int arr = json_get(&doc, root, "results");
		for (int i = 0; i < json_len(&doc, arr) && n < limit; i++) {
			int it = json_at(&doc, arr, i);
			if (list == ABS_L_SERIES) {
				abs_item_t *m = &out[n++];
				memset(m, 0, sizeof(*m));
				m->kind = ABS_ITEM_SERIES;
				json_obj_str(&doc, it, "id", m->id, sizeof(m->id));
				json_obj_str(&doc, it, "name", m->title, sizeof(m->title));
				m->count = json_len(&doc, json_get(&doc, it, "books"));
			} else {
				read_book(&doc, it, &out[n++]);
			}
		}
		long total = json_obj_long(&doc, root, "total", -1);
		*more = total >= 0 ? offset + n < total : n == limit;
	}
	*count = n;
	json_free(&doc);
	free(body);
	return true;
}

bool abs_cover_url(const char *id, int px, char *url, size_t size) {
	if (!id || !id[0]) {
		return false;
	}
	char at[200];
	pthread_mutex_lock(&lock);
	snprintf(at, sizeof(at), "%s", base);
	pthread_mutex_unlock(&lock);
	if (!at[0]) {
		return false;
	}
	// No token: Audiobookshelf serves covers without one, and a token in the
	// URL would change the name the cover is cached under at every refresh.
	snprintf(url, size, "%s/api/items/%s/cover?width=%d&format=jpeg", at, id, px);
	return true;
}

// ---------------------------------------------------------------------------
// One book
// ---------------------------------------------------------------------------

static char *json_dup(const json_doc_t *doc, int tok) {
	if (tok < 0 || doc->toks[tok].type != JSON_STRING) {
		return NULL;
	}
	size_t len = (size_t)(doc->toks[tok].end - doc->toks[tok].start);
	char *s = malloc(len + 1);
	if (s && !json_str(doc, tok, s, len + 1)) {
		free(s);
		return NULL;
	}
	return s;
}

static int by_index(const void *a, const void *b) {
	const long *x = a, *y = b;
	return (x[0] > y[0]) - (x[0] < y[0]);
}

bool abs_book_get(const char *id, abs_book_t *out) {
	memset(out, 0, sizeof(*out));
	char path[200];
	snprintf(path, sizeof(path), "/api/items/%s?expanded=1&include=progress", id);
	char *body;
	json_doc_t doc;
	if (!get_json(path, &body, &doc)) {
		return false;
	}
	int it = json_root(&doc);
	int media = json_get(&doc, it, "media");
	int meta = json_get(&doc, media, "metadata");
	snprintf(out->id, sizeof(out->id), "%s", id);
	json_obj_str(&doc, meta, "title", out->title, sizeof(out->title));
	json_obj_str(&doc, meta, "authorName", out->author, sizeof(out->author));
	json_obj_str(&doc, meta, "narratorName", out->narrator, sizeof(out->narrator));
	if (!json_obj_str(&doc, meta, "seriesName", out->series, sizeof(out->series)) || !out->series[0]) {
		json_str(&doc, json_path(&doc, meta, "series.0.name"), out->series, sizeof(out->series));
	}
	out->description = json_dup(&doc, json_get(&doc, meta, "description"));
	out->duration = json_double(&doc, json_get(&doc, media, "duration"), 0);
	out->size = json_llong(&doc, json_get(&doc, media, "size"), 0);

	// The audio files by their index, the excluded ones left out: the order
	// the server plays them in and counts the book's time by.
	int files = json_get(&doc, media, "audioFiles");
	int n = json_len(&doc, files);
	long(*order)[2] = n > 0 ? calloc((size_t)n, sizeof(*order)) : NULL;
	out->files = n > 0 ? calloc((size_t)n, sizeof(abs_file_t)) : NULL;
	int kept = 0;
	if (order && out->files) {
		for (int i = 0; i < n; i++) {
			int f = json_at(&doc, files, i);
			if (json_obj_bool(&doc, f, "exclude", false)) {
				continue;
			}
			order[kept][0] = json_obj_long(&doc, f, "index", i);
			order[kept][1] = f;
			kept++;
		}
		qsort(order, (size_t)kept, sizeof(*order), by_index);
		for (int i = 0; i < kept; i++) {
			int f = (int)order[i][1];
			abs_file_t *af = &out->files[i];
			json_obj_str(&doc, f, "ino", af->ino, sizeof(af->ino));
			json_str(&doc, json_path(&doc, f, "metadata.ext"), af->ext, sizeof(af->ext));
			af->duration = json_double(&doc, json_get(&doc, f, "duration"), 0);
			af->size = json_llong(&doc, json_path(&doc, f, "metadata.size"), 0);
			for (char *c = af->ext; *c; c++) {
				*c = (char)(*c >= 'A' && *c <= 'Z' ? *c + 32 : *c);
			}
		}
	}
	free(order);
	out->file_count = kept;

	int pr = json_get(&doc, it, "userMediaProgress");
	if (pr >= 0 && doc.toks[pr].type == JSON_OBJECT) {
		out->has_progress = true;
		out->progress_time = json_double(&doc, json_get(&doc, pr, "currentTime"), 0);
		out->finished = json_obj_bool(&doc, pr, "isFinished", false);
	}
	json_free(&doc);
	free(body);
	return out->title[0] != '\0';
}

void abs_book_free(abs_book_t *b) {
	free(b->description);
	free(b->files);
	b->description = NULL;
	b->files = NULL;
	b->file_count = 0;
}

// ---------------------------------------------------------------------------
// The copy on the card
// ---------------------------------------------------------------------------

static bool audiobooks_folder(char *out, size_t size) {
	pthread_mutex_lock(&lock);
	bool ok = card_root[0] != '\0';
	if (ok) {
		snprintf(out, size, "%s/%s", card_root, AUDIOBOOKDB_FOLDER);
	}
	pthread_mutex_unlock(&lock);
	return ok;
}

bool abs_local_dir(const char *id, const char *author, const char *title, char *dir, size_t size) {
	char root[600], au[200], ti[200];
	if (!audiobooks_folder(root, sizeof(root))) {
		return false;
	}
	podcastdl_safe_name(author, "Unknown author", au, sizeof(au));
	podcastdl_safe_name(title, id, ti, sizeof(ti));
	int n = snprintf(dir, size, "%s/%s/%s", root, au, ti);
	return n > 0 && (size_t)n < size;
}

bool abs_marker_read(const char *dir, abs_marker_t *m) {
	memset(m, 0, sizeof(*m));
	char path[1100];
	snprintf(path, sizeof(path), "%s/" ABS_MARKER, dir);
	FILE *f = fopen(path, "r");
	if (!f) {
		return false;
	}
	char line[400];
	int cap = 0;
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (strncmp(line, "id=", 3) == 0) {
			snprintf(m->id, sizeof(m->id), "%.63s", line + 3);
		} else if (strncmp(line, "user=", 5) == 0) {
			snprintf(m->user, sizeof(m->user), "%.63s", line + 5);
		} else if (strncmp(line, "file=", 5) == 0 && m->count < ABS_MARKER_FILES_MAX) {
			char *tab = strchr(line + 5, '\t');
			if (!tab) {
				continue;
			}
			if (m->count == cap) {
				cap = cap ? cap * 2 : 8;
				void *nn = realloc(m->names, sizeof(*m->names) * (size_t)cap);
				void *nd = nn ? realloc(m->durations, sizeof(double) * (size_t)cap) : NULL;
				if (nn) {
					m->names = nn;
				}
				if (!nn || !nd) {
					break;
				}
				m->durations = nd;
			}
			m->durations[m->count] = atof(line + 5);
			snprintf(m->names[m->count], sizeof(m->names[0]), "%s", tab + 1);
			m->total += m->durations[m->count];
			m->count++;
		}
	}
	fclose(f);
	if (!m->id[0] || m->count == 0) {
		abs_marker_free(m);
		return false;
	}
	return true;
}

void abs_marker_free(abs_marker_t *m) {
	free(m->names);
	free(m->durations);
	m->names = NULL;
	m->durations = NULL;
	m->count = 0;
}

static bool dir_is_item(const char *dir, const char *id) {
	abs_marker_t m;
	if (!abs_marker_read(dir, &m)) {
		return false;
	}
	bool same = strcmp(m.id, id) == 0;
	abs_marker_free(&m);
	return same;
}

bool abs_is_downloaded(const char *id, const char *author, const char *title) {
	char dir[1000];
	return abs_local_dir(id, author, title, dir, sizeof(dir)) && dir_is_item(dir, id);
}

static int rm_entry(const char *path, const struct stat *st, int type, struct FTW *ftw) {
	(void)st;
	(void)ftw;
	if (type == FTW_DP) {
		rmdir(path);
	} else {
		unlink(path);
	}
	return 0;
}

// Only ever one of ours: a staging folder or a book's folder, both under the
// Audiobooks folder.
static void rm_tree(const char *dir) {
	if (!strstr(dir, "/" AUDIOBOOKDB_FOLDER "/")) {
		return;
	}
	nftw(dir, rm_entry, 8, FTW_DEPTH | FTW_PHYS | FTW_MOUNT);
}

bool abs_delete_local(const char *id, const char *author, const char *title) {
	char dir[1000];
	if (!abs_local_dir(id, author, title, dir, sizeof(dir)) || !dir_is_item(dir, id)) {
		return false;
	}
	rm_tree(dir);
	audiobookdb_remove_under(dir);
	// The author's folder too, when this was all it held.
	struct stat st;
	bool gone = stat(dir, &st) != 0;
	char *slash = strrchr(dir, '/');
	if (slash) {
		*slash = '\0';
		rmdir(dir);
	}
	sync();
	return gone;
}

// ---------------------------------------------------------------------------
// Downloading
// ---------------------------------------------------------------------------

typedef struct {
	char id[ABS_ID_MAX];
	char title[160];
	char author[128];
	char user[ABS_ID_MAX];
	int count;
	abs_file_t *files;
} dl_job_t;

static abs_dl_status_t dl;
static volatile bool dl_cancel;
static http_stream_t *dl_stream; // under the lock, NULL outside a body

static void dl_fail(const char *key) {
	pthread_mutex_lock(&lock);
	if (!dl.error) {
		dl.error = key;
	}
	pthread_mutex_unlock(&lock);
}

// The name of file k on the card.
static void dl_name(const dl_job_t *job, int k, char *out, size_t size) {
	char ti[200];
	podcastdl_safe_name(job->title, job->id, ti, sizeof(ti));
	if (strlen(ti) > 100) { // NNN + title + ext stays well inside a FAT name
		ti[100] = '\0';
		podcastdl_safe_name(ti, job->id, ti, sizeof(ti));
	}
	const char *ext = job->files[k].ext[0] ? job->files[k].ext : ".mp3";
	if (job->count == 1) {
		snprintf(out, size, "%s%s", ti, ext);
	} else {
		snprintf(out, size, "%03d %s%s", k + 1, ti, ext);
	}
}

// One file into `dest`, via `dest`.part. The token goes in the query: the
// stream reader sends no headers of its own, and Audiobookshelf accepts it
// there.
static bool dl_file(const dl_job_t *job, int k, const char *dest, long long before) {
	// A cheap authenticated call first, so an access token that ran out is
	// refreshed before the long request, which cannot say "401".
	char path[200], *body = NULL;
	snprintf(path, sizeof(path), "/api/me/progress/%s", job->id);
	int status = request("GET", path, NULL, &body, TIMEOUT);
	free(body);
	if (status == 0 || status == 401) {
		dl_fail(status == 401 ? "msrv_signed_out" : "msrv_unreachable");
		return false;
	}
	char at[200];
	if (!pick_base(at, sizeof(at))) {
		dl_fail("msrv_unreachable");
		return false;
	}
	char *url = malloc(TOKEN_MAX + 400);
	http_stream_t *st = calloc(1, sizeof(*st));
	if (!url || !st) {
		free(url);
		free(st);
		return false;
	}
	pthread_mutex_lock(&lock);
	snprintf(url, TOKEN_MAX + 400, "%s/api/items/%s/file/%s?token=%s", at, job->id, job->files[k].ino, S.access);
	pthread_mutex_unlock(&lock);
	bool opened = http_stream_open(st, url, DL_TIMEOUT_SECS);
	free(url);
	if (!opened) {
		fprintf(stderr, "abs: file %d of %s does not open\n", k + 1, job->id);
		dl_fail("msrv_server_error");
		free(st);
		return false;
	}
	pthread_mutex_lock(&lock);
	dl_stream = st;
	pthread_mutex_unlock(&lock);

	char part[1200];
	snprintf(part, sizeof(part), "%s.part", dest);
	long long want = st->content_length > 0 ? st->content_length : job->files[k].size;
	bool ok = false;
	long long done = 0;
	FILE *f = dl_cancel ? NULL : fopen(part, "wb");
	char *buf = f ? malloc(DL_CHUNK) : NULL;
	if (f && buf) {
		ok = true;
		while (!dl_cancel) {
			int n = http_stream_read(st, buf, DL_CHUNK);
			if (n < 0) {
				ok = false;
				break;
			}
			if (n == 0) {
				break;
			}
			if (fwrite(buf, 1, (size_t)n, f) != (size_t)n) {
				fprintf(stderr, "abs: write failed: %s\n", strerror(errno));
				dl_fail("abs_card_full");
				ok = false;
				break;
			}
			done += n;
			pthread_mutex_lock(&lock);
			dl.done = before + done;
			pthread_mutex_unlock(&lock);
		}
	}
	free(buf);
	if (f && fclose(f) != 0) {
		ok = false;
	}
	if (dl_cancel || done == 0 || (want > 0 && done != want)) {
		ok = false;
	}
	pthread_mutex_lock(&lock);
	dl_stream = NULL;
	pthread_mutex_unlock(&lock);
	http_stream_close(st);
	free(st);
	if (ok && rename(part, dest) != 0) {
		ok = false;
	}
	if (!ok) {
		remove(part);
		dl_fail("msrv_server_error");
	}
	return ok;
}

static bool dl_write_marker(const dl_job_t *job, const char *stage) {
	char path[1100], tmp[1110];
	snprintf(path, sizeof(path), "%s/" ABS_MARKER, stage);
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE *f = fopen(tmp, "w");
	if (!f) {
		return false;
	}
	fprintf(f, "id=%s\nuser=%s\n", job->id, job->user);
	for (int k = 0; k < job->count; k++) {
		char name[300];
		dl_name(job, k, name, sizeof(name));
		fprintf(f, "file=%.3f\t%s\n", job->files[k].duration, name);
	}
	bool ok = fclose(f) == 0 && rename(tmp, path) == 0;
	if (!ok) {
		remove(tmp);
	}
	return ok;
}

// Staging folders of other books: abandoned downloads.
static void dl_sweep(const char *root, const char *keep) {
	char stage_root[700];
	snprintf(stage_root, sizeof(stage_root), "%s/" STAGE_FOLDER, root);
	DIR *d = opendir(stage_root);
	if (!d) {
		return;
	}
	struct dirent *e;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.' || strcmp(e->d_name, keep) == 0) {
			continue;
		}
		char p[1000];
		snprintf(p, sizeof(p), "%s/%s", stage_root, e->d_name);
		rm_tree(p);
	}
	closedir(d);
}

static bool dl_run(dl_job_t *job) {
	char root[600], stage[800], dir[1000];
	if (!audiobooks_folder(root, sizeof(root)) || !abs_local_dir(job->id, job->author, job->title, dir, sizeof(dir))) {
		dl_fail("abs_no_card");
		return false;
	}
	mkdir(root, 0755);
	snprintf(stage, sizeof(stage), "%s/" STAGE_FOLDER, root);
	mkdir(stage, 0755);
	dl_sweep(root, job->id);
	snprintf(stage, sizeof(stage), "%s/" STAGE_FOLDER "/%s", root, job->id);
	mkdir(stage, 0755);

	long long before = 0;
	for (int k = 0; k < job->count && !dl_cancel; k++) {
		pthread_mutex_lock(&lock);
		dl.file = k + 1;
		dl.done = before;
		pthread_mutex_unlock(&lock);
		char name[300], dest[1100];
		dl_name(job, k, name, sizeof(name));
		snprintf(dest, sizeof(dest), "%s/%s", stage, name);
		struct stat st;
		bool have = stat(dest, &st) == 0 && st.st_size > 0 &&
					(job->files[k].size <= 0 || st.st_size == job->files[k].size); // from an earlier try
		if (!have && !dl_file(job, k, dest, before)) {
			return false;
		}
		before += job->files[k].size > 0 ? job->files[k].size : (stat(dest, &st) == 0 ? st.st_size : 0);
	}
	if (dl_cancel || !dl_write_marker(job, stage)) {
		return false;
	}

	// Into place. A folder of the same name that is not this book's copy is
	// the user's own and stays.
	struct stat st;
	if (stat(dir, &st) == 0) {
		if (!dir_is_item(dir, job->id)) {
			dl_fail("abs_folder_taken");
			return false;
		}
		rm_tree(dir);
	}
	char author_dir[1000];
	snprintf(author_dir, sizeof(author_dir), "%s", dir);
	char *slash = strrchr(author_dir, '/');
	if (slash) {
		*slash = '\0';
		mkdir(author_dir, 0755);
	}
	if (rename(stage, dir) != 0) {
		fprintf(stderr, "abs: rename to %s failed: %s\n", dir, strerror(errno));
		dl_fail("abs_card_full");
		return false;
	}
	sync();

	// Into the audiobook index. A scan running now finds it by itself.
	for (int i = 0; i < 120 && audiobookdb_add_folder(root, dir) < 0 && audiobookdb_scan_running(); i++) {
		sleep(1);
	}
	return true;
}

static void *dl_main(void *arg) {
	dl_job_t *job = arg;
	thread_be_low_priority("abs download");
	bool ok = !dl_cancel && dl_run(job);
	if (dl_cancel) {
		char root[600], stage[800];
		if (audiobooks_folder(root, sizeof(root))) {
			snprintf(stage, sizeof(stage), "%s/" STAGE_FOLDER "/%s", root, job->id);
			rm_tree(stage);
		}
	}
	printf("abs: download of %s %s\n", job->id, ok ? "complete" : dl_cancel ? "cancelled" : "failed");
	pthread_mutex_lock(&lock);
	dl.state = ok ? ABS_DL_DONE : dl_cancel ? ABS_DL_CANCELLED : ABS_DL_FAILED;
	if (ok || dl_cancel) {
		dl.error = NULL;
	} else if (!dl.error) {
		dl.error = "msrv_server_error";
	}
	pthread_mutex_unlock(&lock);
	free(job->files);
	free(job);
	return NULL;
}

bool abs_download_start(const abs_book_t *b) {
	if (!b || b->file_count <= 0 || !b->files) {
		return false;
	}
	char root[600];
	if (!audiobooks_folder(root, sizeof(root))) {
		return false;
	}
	dl_job_t *job = calloc(1, sizeof(*job));
	abs_file_t *files = calloc((size_t)b->file_count, sizeof(*files));
	if (!job || !files) {
		free(job);
		free(files);
		return false;
	}
	memcpy(files, b->files, sizeof(*files) * (size_t)b->file_count);
	job->files = files;
	job->count = b->file_count;
	snprintf(job->id, sizeof(job->id), "%s", b->id);
	snprintf(job->title, sizeof(job->title), "%s", b->title);
	snprintf(job->author, sizeof(job->author), "%s", b->author);

	long long total = 0;
	for (int k = 0; k < b->file_count; k++) {
		total += b->files[k].size;
	}
	pthread_mutex_lock(&lock);
	if (dl.state == ABS_DL_RUNNING) {
		pthread_mutex_unlock(&lock);
		free(files);
		free(job);
		return false;
	}
	snprintf(job->user, sizeof(job->user), "%s", S.user_id);
	memset(&dl, 0, sizeof(dl));
	dl.state = ABS_DL_RUNNING;
	snprintf(dl.id, sizeof(dl.id), "%s", b->id);
	dl.files = b->file_count;
	dl.file = 1;
	dl.total = total;
	dl_cancel = false;
	pthread_mutex_unlock(&lock);

	pthread_t thread;
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	pthread_attr_setstacksize(&attr, 256 * 1024);
	bool started = pthread_create(&thread, &attr, dl_main, job) == 0;
	pthread_attr_destroy(&attr);
	if (!started) {
		free(files);
		free(job);
		pthread_mutex_lock(&lock);
		dl.state = ABS_DL_FAILED;
		pthread_mutex_unlock(&lock);
		return false;
	}
	return true;
}

void abs_download_cancel(void) {
	pthread_mutex_lock(&lock);
	if (dl.state == ABS_DL_RUNNING) {
		dl_cancel = true;
		if (dl_stream) {
			http_stream_wake(dl_stream);
		}
	}
	pthread_mutex_unlock(&lock);
}

void abs_download_status(abs_dl_status_t *out) {
	pthread_mutex_lock(&lock);
	*out = dl;
	pthread_mutex_unlock(&lock);
}

void abs_download_acknowledge(void) {
	pthread_mutex_lock(&lock);
	if (dl.state != ABS_DL_RUNNING) {
		memset(&dl, 0, sizeof(dl));
	}
	pthread_mutex_unlock(&lock);
}

bool abs_download_busy(void) {
	pthread_mutex_lock(&lock);
	bool busy = dl.state == ABS_DL_RUNNING;
	pthread_mutex_unlock(&lock);
	return busy;
}

// ---------------------------------------------------------------------------
// Places
// ---------------------------------------------------------------------------

int abs_progress_get(const char *id, double *current, bool *finished, long long *last_update, int timeout_secs) {
	char path[200], *body = NULL;
	snprintf(path, sizeof(path), "/api/me/progress/%s", id);
	int status = request("GET", path, NULL, &body, timeout_secs);
	if (status == 404) {
		free(body);
		return 0;
	}
	json_doc_t doc;
	if (status != 200 || !body || !json_parse(body, &doc)) {
		free(body);
		return -1;
	}
	int root = json_root(&doc);
	if (current) {
		*current = json_double(&doc, json_get(&doc, root, "currentTime"), 0);
	}
	if (finished) {
		*finished = json_obj_bool(&doc, root, "isFinished", false);
	}
	if (last_update) {
		*last_update = json_obj_llong(&doc, root, "lastUpdate", 0);
	}
	json_free(&doc);
	free(body);
	return 1;
}

static pthread_cond_t push_cond = PTHREAD_COND_INITIALIZER;
static place_t pending[UNSENT_MAX];
static int pending_count;
static bool pushing;
static time_t retry_at;

static bool online(void) {
#ifdef HOST_BUILD
	return true;
#else
	wifi_status_t st;
	wifi_get_status(&st);
	return st.state == WIFI_STATE_CONNECTED && st.ip[0];
#endif
}

// Under the lock.
static void unsent_drop(const char *id) {
	for (int i = 0; i < unsent_count; i++) {
		if (strcmp(unsent[i].id, id) == 0) {
			unsent[i] = unsent[--unsent_count];
			sync_dirty = true;
			return;
		}
	}
}

// A place the server did not take, kept to send again. What the server said
// last, as far as this player knows, goes with it.
static void unsent_keep(const place_t *p) {
	pthread_mutex_lock(&lock);
	unsent_drop(p->id);
	if (unsent_count < UNSENT_MAX) {
		place_t *u = &unsent[unsent_count++];
		*u = *p;
		if (!p->again) {
			seen_t *s = seen_find(p->id);
			u->known = s ? s->last : 0;
		}
		u->again = true;
		sync_dirty = true;
	}
	sync_save(p->now);
	pthread_mutex_unlock(&lock);
}

static bool do_push(const place_t *p) {
	char path[200], json[256], *body = NULL;
	snprintf(path, sizeof(path), "/api/me/progress/%s", p->id);
	if (!abs_ready() || !online()) {
		if (abs_ready()) {
			unsent_keep(p);
		}
		return false;
	}
	// Sent again later: not over a place another device has made since.
	if (p->again) {
		long long last = 0;
		int r = abs_progress_get(p->id, NULL, NULL, &last, TIMEOUT);
		if (r < 0) {
			unsent_keep(p);
			return false;
		}
		if (r == 1 && last > p->known) {
			printf("abs: a newer place on the server, the one kept offline dropped\n");
			return true;
		}
	}
	double frac = p->duration > 0 ? p->current / p->duration : 0;
	snprintf(json, sizeof(json), "{\"currentTime\":%.3f,\"duration\":%.3f,\"progress\":%.5f,\"isFinished\":%s}",
			 p->current, p->duration, frac > 1 ? 1 : frac, p->finished ? "true" : "false");
	int status = request("PATCH", path, json, &body, TIMEOUT);
	free(body);
	if (status != 200) {
		if (status != 401) { // signed out: nothing to send it with
			unsent_keep(p);
		}
		return false;
	}
	if (p->again) {
		printf("abs: a place kept offline was sent\n");
	}
	// The PATCH answers "OK": the lastUpdate it made is read back, to know it
	// as this player's own.
	long long last = 0;
	double now_at = 0;
	bool now_fin = false;
	int got = abs_progress_get(p->id, &now_at, &now_fin, &last, TIMEOUT);
	// Audiobookshelf 2.38 does not always take a request as it was sent:
	//   - taking the finished mark off resets the place to 0, whatever the
	//     same request said: sent once more, now that it is unfinished;
	//   - a finished mark with a place a few seconds short of the end is
	//     dropped: sent again on its own.
	const char *again = NULL;
	if (got == 1 && !p->finished && p->current > 1 && fabs(now_at - p->current) > 1) {
		again = json;
	} else if (got == 1 && p->finished && !now_fin) {
		again = "{\"isFinished\":true}";
	}
	if (again) {
		body = NULL;
		if (request("PATCH", path, again, &body, TIMEOUT) == 200) {
			got = abs_progress_get(p->id, NULL, NULL, &last, TIMEOUT);
		}
		free(body);
	}
	if (got == 1) {
		pthread_mutex_lock(&lock);
		seen_set_locked(p->id, last);
		sync_save(p->now);
		pthread_mutex_unlock(&lock);
	}
	return true;
}

// Under the lock: the unsent places back on the queue, when the network is up.
static void unsent_requeue_locked(void) {
	while (unsent_count > 0 && pending_count < UNSENT_MAX) {
		place_t p = unsent[--unsent_count];
		bool newer = false;
		for (int i = 0; i < pending_count; i++) {
			newer |= strcmp(pending[i].id, p.id) == 0;
		}
		if (!newer) {
			pending[pending_count++] = p;
		}
	}
	sync_dirty = true;
}

static void *push_main(void *arg) {
	(void)arg;
	thread_be_background("abs sync");
	pthread_mutex_lock(&lock);
	for (;;) {
		while (pending_count == 0) {
			if (unsent_count > 0 && S.access[0]) {
				// Nothing new to send, places kept offline: looked at again
				// every half minute, sent once the network is back. No
				// request goes out while it is not.
				struct timespec until;
				deadline_in_ms(&until, 30000);
				pthread_cond_timedwait(&push_cond, &lock, &until);
				if (pending_count == 0 && unsent_count > 0 && time(NULL) >= retry_at) {
					pthread_mutex_unlock(&lock);
					bool up = online();
					pthread_mutex_lock(&lock);
					if (up) {
						retry_at = time(NULL) + 60;
						unsent_requeue_locked();
					}
				}
			} else {
				pthread_cond_wait(&push_cond, &lock);
			}
		}
		place_t p = pending[0];
		memmove(&pending[0], &pending[1], sizeof(pending[0]) * (size_t)(pending_count - 1));
		pending_count--;
		pushing = true;
		pthread_mutex_unlock(&lock);

		bool sent = do_push(&p);

		pthread_mutex_lock(&lock);
		pushing = false;
		// A place that went through says the network is there: the kept ones
		// follow it.
		if (sent && unsent_count > 0 && pending_count == 0) {
			unsent_requeue_locked();
		}
		sync_save(false);
	}
	return NULL;
}

static void push_thread_start(void) {
	static bool started;
	if (started) {
		return;
	}
	pthread_t thread;
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	pthread_attr_setstacksize(&attr, 128 * 1024);
	started = pthread_create(&thread, &attr, push_main, NULL) == 0;
	pthread_attr_destroy(&attr);
}

void abs_push(const char *id, double current, double duration, bool finished, bool now) {
	if (!id || !id[0]) {
		return;
	}
	pthread_mutex_lock(&lock);
	if (!S.access[0]) {
		pthread_mutex_unlock(&lock);
		return;
	}
	unsent_drop(id); // this place is newer
	place_t *p = NULL;
	for (int i = 0; i < pending_count; i++) {
		if (strcmp(pending[i].id, id) == 0) {
			p = &pending[i];
		}
	}
	if (!p && pending_count < UNSENT_MAX) {
		p = &pending[pending_count++];
		memset(p, 0, sizeof(*p));
		snprintf(p->id, sizeof(p->id), "%s", id);
	}
	if (p) {
		p->current = current;
		p->duration = duration;
		p->finished = finished;
		p->now = p->now || now;
		p->again = false;
		pthread_cond_signal(&push_cond);
	}
	pthread_mutex_unlock(&lock);
}

bool abs_network_wanted(void) {
	pthread_mutex_lock(&lock);
	bool wanted = requests_in_flight > 0 || pushing || pending_count > 0;
	pthread_mutex_unlock(&lock);
	return wanted;
}
