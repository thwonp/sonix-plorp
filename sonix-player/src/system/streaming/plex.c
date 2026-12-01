#define _GNU_SOURCE 1

#include "plex.h"

#include "src/system/core/config.h"
#include "src/system/core/json.h"
#include "src/system/net/http.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#define PRODUCT "Sonix Plorp"
#define VERSION "0.1"
#define DEVICE_NAME "HiBy R1"
// Chrome, not Linux: with Linux the transcoder answers 400 (found on Muse+).
#define PLATFORM "Chrome"

#define PLEX_TV "https://plex.tv/api/v2"
#define TIMEOUT 15
#define PROBE_LOCAL_TIMEOUT 3
#define PROBE_REMOTE_TIMEOUT 6
#define BODY_MAX (2 * 1024 * 1024)
#define BASE_TTL_SECS 300
#define MAX_CONNS 8

// ---------------------------------------------------------------------------
// The session file (see jellyfin.c for why it is not in the settings)
// ---------------------------------------------------------------------------

typedef struct {
	char client_id[40];
	char account_token[128];
	char user[96];
	char server_id[64];
	char server_name[96];
	char server_token[128];
	// The server's addresses, best first: "url|url|...".
	char conns[1200];
	char tailnet[160];
	char library[MSRV_ID_MAX];
	char library_name[96];
	int quality;
	int dl_quality; // downloads: 0 = original, else MP3 kbps
} session_t;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static session_t S;
static char base[200];
static time_t base_at;
static long pin_id;
static __thread const char *last_err;

// What plex_servers() found last, for plex_set_server().
typedef struct {
	plex_server_t s;
	char token[128];
	char conns[1200];
} found_server_t;
static found_server_t found[PLEX_MAX_SERVERS];
static int found_count;

#define FIELDS(X)                                                                                                      \
	X(client_id) X(account_token) X(user) X(server_id) X(server_name) X(server_token) X(conns) X(tailnet) X(library) \
		X(library_name)

static void session_path(char *out, size_t size) {
	const char *cfg = config_path();
	const char *slash = cfg ? strrchr(cfg, '/') : NULL;
	if (slash) {
		snprintf(out, size, "%.*s/plex_session.ini", (int)(slash - cfg), cfg);
	} else {
		snprintf(out, size, "plex_session.ini");
	}
}

static void session_load(void) {
	char path[512];
	session_path(path, sizeof(path));
	FILE *f = fopen(path, "r");
	if (!f) {
		return;
	}
	char line[1400];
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
		if (strcmp(k, "quality") == 0) {
			S.quality = atoi(v);
		} else if (strcmp(k, "dl_quality") == 0) {
			S.dl_quality = atoi(v);
		}
	}
	fclose(f);
}

// Caller holds the lock.
static void session_save(void) {
	char path[512], tmp[520];
	session_path(path, sizeof(path));
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE *f = fopen(tmp, "w");
	if (!f) {
		return;
	}
#define SAVE(name) fprintf(f, "%s = %s\n", #name, S.name);
	FIELDS(SAVE)
#undef SAVE
	fprintf(f, "quality = %d\n", S.quality);
	fprintf(f, "dl_quality = %d\n", S.dl_quality);
	if (fclose(f) == 0) {
		rename(tmp, path);
	}
}

// ---------------------------------------------------------------------------
// Requests
// ---------------------------------------------------------------------------

static void plex_headers(char *out, size_t size, const char *token) {
	char cid[40];
	pthread_mutex_lock(&lock);
	snprintf(cid, sizeof(cid), "%s", S.client_id);
	pthread_mutex_unlock(&lock);
	snprintf(out, size,
			 "Accept: application/json\r\n"
			 "X-Plex-Product: " PRODUCT "\r\n"
			 "X-Plex-Version: " VERSION "\r\n"
			 "X-Plex-Platform: " PLATFORM "\r\n"
			 "X-Plex-Device-Name: " DEVICE_NAME "\r\n"
			 "X-Plex-Client-Identifier: %s\r\n"
			 "%s%s%s",
			 cid, token && token[0] ? "X-Plex-Token: " : "", token && token[0] ? token : "",
			 token && token[0] ? "\r\n" : "");
}

static bool request_url(const char *url, const char *method, const char *token, char **out, int timeout,
						int *status) {
	char headers[700];
	plex_headers(headers, sizeof(headers), token);
	bool post = method && strcmp(method, "GET") != 0;
	http_req_t req = {
		.method = method,
		.extra_headers = headers,
		// An empty body still sends Content-Length (see jellyfin.c).
		.body = post ? "" : NULL,
		.content_type = post ? "application/json" : NULL,
		.want_error_body = true,
		.allow_empty_body = true,
		.http11 = true, // plex.tv refuses HTTP/1.0 (426)
	};
	size_t len = 0;
	*status = 0;
	*out = NULL;
	return http_request(url, &req, out, &len, BODY_MAX, timeout, status);
}

// plex.tv, with the account token.
static bool tv_request(const char *method, const char *path, char **out, int *status) {
	char url[600], token[128];
	pthread_mutex_lock(&lock);
	snprintf(token, sizeof(token), "%s", S.account_token);
	pthread_mutex_unlock(&lock);
	snprintf(url, sizeof(url), PLEX_TV "%s", path);
	if (!request_url(url, method, token, out, TIMEOUT, status)) {
		last_err = "msrv_unreachable";
		return false;
	}
	if (*status == 401) {
		last_err = "msrv_signed_out";
		free(*out);
		*out = NULL;
		return false;
	}
	return true;
}

static bool probe(const char *at, int timeout) {
	char url[300], token[128], want[64];
	pthread_mutex_lock(&lock);
	snprintf(token, sizeof(token), "%s", S.server_token);
	snprintf(want, sizeof(want), "%s", S.server_id);
	pthread_mutex_unlock(&lock);
	snprintf(url, sizeof(url), "%s/identity", at);
	char *body = NULL;
	int status = 0;
	if (!request_url(url, "GET", token, &body, timeout, &status) || status != 200 || !body) {
		free(body);
		return false;
	}
	bool same = false;
	json_doc_t doc;
	if (json_parse(body, &doc)) {
		char id[64] = "";
		json_str(&doc, json_path(&doc, json_root(&doc), "MediaContainer.machineIdentifier"), id, sizeof(id));
		same = id[0] && strcmp(id, want) == 0;
		json_free(&doc);
	}
	free(body);
	return same;
}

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

// The base to use: the cached one while fresh, else the first address that
// answers as the chosen server. The away address goes after the home ones
// and before Plex's remote and relay addresses (all marked by plex_set_server
// with a leading '~').
static bool pick_base(char *out, size_t size) {
	char conns[1200], tailnet[200];
	pthread_mutex_lock(&lock);
	if (base[0] && time(NULL) - base_at < BASE_TTL_SECS) {
		snprintf(out, size, "%s", base);
		pthread_mutex_unlock(&lock);
		return true;
	}
	snprintf(conns, sizeof(conns), "%s", S.conns);
	normalise(S.tailnet, tailnet, sizeof(tailnet));
	pthread_mutex_unlock(&lock);

	char *tries[MAX_CONNS * 2 + 1];
	int n = 0;
	bool tailnet_done = false;
	for (char *save = NULL, *tok = strtok_r(conns, "|", &save); tok && n < MAX_CONNS * 2; tok = strtok_r(NULL, "|", &save)) {
		if (tok[0] == '~' && !tailnet_done) {
			if (tailnet[0]) {
				tries[n++] = tailnet;
			}
			tailnet_done = true;
		}
		tries[n++] = tok;
	}
	if (!tailnet_done && tailnet[0]) {
		tries[n++] = tailnet;
	}
	for (int i = 0; i < n; i++) {
		bool remote = tries[i][0] == '~';
		const char *at = remote ? tries[i] + 1 : tries[i];
		if (!probe(at, remote ? PROBE_REMOTE_TIMEOUT : PROBE_LOCAL_TIMEOUT)) {
			continue;
		}
		pthread_mutex_lock(&lock);
		snprintf(base, sizeof(base), "%s", at);
		base_at = time(NULL);
		pthread_mutex_unlock(&lock);
		snprintf(out, size, "%s", at);
		printf("plex: using %s\n", at);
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

// A request to the chosen server, wherever it answers. `*status` gets the code
// when given.
static bool server_req(const char *method, const char *path, char **out, int *status_out) {
	for (int attempt = 0; attempt < 2; attempt++) {
		char at[200], token[128], url[1200];
		if (!pick_base(at, sizeof(at))) {
			return false;
		}
		pthread_mutex_lock(&lock);
		snprintf(token, sizeof(token), "%s", S.server_token);
		pthread_mutex_unlock(&lock);
		snprintf(url, sizeof(url), "%s%s", at, path);
		int status = 0;
		char *body = NULL;
		if (request_url(url, method, token, &body, TIMEOUT, &status)) {
			if (status_out) {
				*status_out = status;
			}
			if (status == 401) {
				free(body);
				last_err = "msrv_signed_out";
				return false;
			}
			bool get = strcmp(method, "GET") == 0;
			if (status >= 400 || (get && !body)) {
				free(body);
				last_err = "msrv_server_error";
				return false;
			}
			if (out) {
				*out = body;
			} else {
				free(body);
			}
			return true;
		}
		free(body);
		drop_base();
	}
	last_err = "msrv_unreachable";
	return false;
}

static bool server_get(const char *path, char **out) { return server_req("GET", path, out, NULL); }

// ---------------------------------------------------------------------------
// Setup
// ---------------------------------------------------------------------------

void plex_init(void) {
	pthread_mutex_lock(&lock);
	memset(&S, 0, sizeof(S));
	S.quality = 192;
	S.dl_quality = 192;
	session_load();
	if (!S.client_id[0]) {
		srand((unsigned)time(NULL) ^ ((unsigned)getpid() << 8));
		for (int i = 0; i < 32; i++) {
			S.client_id[i] = "0123456789abcdef"[rand() % 16];
		}
		S.client_id[32] = '\0';
		session_save();
	}
	pthread_mutex_unlock(&lock);
}

void plex_info(plex_info_t *out) {
	memset(out, 0, sizeof(*out));
	pthread_mutex_lock(&lock);
	snprintf(out->server_name, sizeof(out->server_name), "%s", S.server_name);
	snprintf(out->tailnet, sizeof(out->tailnet), "%s", S.tailnet);
	snprintf(out->user, sizeof(out->user), "%s", S.user);
	snprintf(out->library_name, sizeof(out->library_name), "%s", S.library_name);
	out->quality = S.quality;
	out->dl_quality = S.dl_quality;
	out->signed_in = S.account_token[0] != '\0';
	out->have_server = S.server_id[0] != '\0';
	pthread_mutex_unlock(&lock);
}

void plex_set_tailnet(const char *tailnet) {
	pthread_mutex_lock(&lock);
	snprintf(S.tailnet, sizeof(S.tailnet), "%s", tailnet);
	base[0] = '\0';
	session_save();
	pthread_mutex_unlock(&lock);
}

void plex_set_quality(int kbps) {
	pthread_mutex_lock(&lock);
	S.quality = kbps;
	session_save();
	pthread_mutex_unlock(&lock);
}

void plex_set_download_quality(int kbps) {
	pthread_mutex_lock(&lock);
	S.dl_quality = kbps;
	session_save();
	pthread_mutex_unlock(&lock);
}

bool plex_pin_begin(char *code, size_t code_size) {
	char *body = NULL;
	int status = 0;
	code[0] = '\0';
	// Not "strong": the short code is the one plex.tv/link takes.
	if (!tv_request("POST", "/pins?strong=false", &body, &status) || (status != 200 && status != 201) || !body) {
		fprintf(stderr, "plex: PIN request failed (%d): %.200s\n", status, body ? body : "");
		free(body);
		if (!last_err) {
			last_err = "msrv_server_error";
		}
		return false;
	}
	json_doc_t doc;
	bool ok = json_parse(body, &doc);
	if (ok) {
		int root = json_root(&doc);
		pthread_mutex_lock(&lock);
		pin_id = json_obj_long(&doc, root, "id", 0);
		pthread_mutex_unlock(&lock);
		json_obj_str(&doc, root, "code", code, code_size);
		json_free(&doc);
	}
	free(body);
	return ok && code[0];
}

bool plex_pin_poll(bool *failed) {
	*failed = false;
	long id;
	pthread_mutex_lock(&lock);
	id = pin_id;
	pthread_mutex_unlock(&lock);
	if (id <= 0) {
		*failed = true;
		return false;
	}
	char path[64];
	snprintf(path, sizeof(path), "/pins/%ld", id);
	char *body = NULL;
	int status = 0;
	if (!tv_request("GET", path, &body, &status) || !body) {
		free(body);
		*failed = status == 404; // expired
		return false;
	}
	char token[128] = "";
	json_doc_t doc;
	if (json_parse(body, &doc)) {
		json_obj_str(&doc, json_root(&doc), "authToken", token, sizeof(token));
		json_free(&doc);
	}
	free(body);
	if (!token[0]) {
		return false;
	}
	pthread_mutex_lock(&lock);
	snprintf(S.account_token, sizeof(S.account_token), "%s", token);
	S.server_id[0] = S.server_name[0] = S.server_token[0] = S.conns[0] = '\0';
	S.library[0] = S.library_name[0] = '\0';
	base[0] = '\0';
	session_save();
	pthread_mutex_unlock(&lock);

	// The account's name, for the settings page. Not worth failing over.
	body = NULL;
	if (tv_request("GET", "/user", &body, &status) && body) {
		json_doc_t u;
		if (json_parse(body, &u)) {
			char name[96] = "";
			int root = json_root(&u);
			if (!json_obj_str(&u, root, "username", name, sizeof(name)) || !name[0]) {
				json_obj_str(&u, root, "email", name, sizeof(name));
			}
			pthread_mutex_lock(&lock);
			snprintf(S.user, sizeof(S.user), "%s", name);
			session_save();
			pthread_mutex_unlock(&lock);
			json_free(&u);
		}
	}
	free(body);
	printf("plex: signed in\n");
	return true;
}

void plex_logout(void) {
	pthread_mutex_lock(&lock);
	char cid[40];
	snprintf(cid, sizeof(cid), "%s", S.client_id);
	memset(&S, 0, sizeof(S));
	snprintf(S.client_id, sizeof(S.client_id), "%s", cid);
	S.quality = 192;
	S.dl_quality = 192;
	base[0] = '\0';
	session_save();
	pthread_mutex_unlock(&lock);
}

int plex_servers(plex_server_t *out, int max) {
	char *body = NULL;
	int status = 0;
	if (!tv_request("GET", "/resources?includeHttps=1&includeRelay=1", &body, &status) || status != 200 || !body) {
		free(body);
		return -1;
	}
	json_doc_t doc;
	if (!json_parse(body, &doc)) {
		free(body);
		last_err = "msrv_server_error";
		return -1;
	}
	int root = json_root(&doc);
	int n = 0;
	for (int i = 0; i < json_len(&doc, root) && n < PLEX_MAX_SERVERS; i++) {
		int r = json_at(&doc, root, i);
		char provides[96] = "";
		json_obj_str(&doc, r, "provides", provides, sizeof(provides));
		if (!strstr(provides, "server")) {
			continue;
		}
		found_server_t *f = &found[n];
		memset(f, 0, sizeof(*f));
		json_obj_str(&doc, r, "clientIdentifier", f->s.id, sizeof(f->s.id));
		json_obj_str(&doc, r, "name", f->s.name, sizeof(f->s.name));
		json_obj_str(&doc, r, "accessToken", f->token, sizeof(f->token));
		f->s.owned = json_obj_bool(&doc, r, "owned", false);

		// Best first: the LAN address over plain http, then Plex's https name
		// for it; then (marked '~', slower to probe) remote, then relay.
		int conns = json_get(&doc, r, "connections");
		size_t used = 0;
		for (int pass = 0; pass < 4; pass++) {
			for (int c = 0; c < json_len(&doc, conns); c++) {
				int cn = json_at(&doc, conns, c);
				bool local = json_obj_bool(&doc, cn, "local", false);
				bool relay = json_obj_bool(&doc, cn, "relay", false);
				char uri[200] = "", addr[80] = "", entry[240] = "";
				json_obj_str(&doc, cn, "uri", uri, sizeof(uri));
				json_obj_str(&doc, cn, "address", addr, sizeof(addr));
				long port = json_obj_long(&doc, cn, "port", 32400);
				if (pass == 0 && local && !relay && addr[0]) {
					snprintf(entry, sizeof(entry), "http://%s:%ld", addr, port);
				} else if (pass == 1 && local && !relay) {
					snprintf(entry, sizeof(entry), "%s", uri);
				} else if (pass == 2 && !local && !relay) {
					snprintf(entry, sizeof(entry), "~%s", uri);
				} else if (pass == 3 && relay) {
					snprintf(entry, sizeof(entry), "~%s", uri);
				}
				if (entry[0] && entry[strlen(entry) - 1] != '~' && strlen(entry) > 1 &&
					used + strlen(entry) + 2 < sizeof(f->conns)) {
					used += (size_t)snprintf(f->conns + used, sizeof(f->conns) - used, "%s%s", used ? "|" : "", entry);
				}
			}
		}
		if (f->s.id[0]) {
			if (n < max) {
				out[n] = f->s;
			}
			n++;
		}
	}
	json_free(&doc);
	free(body);
	found_count = n;
	return n < max ? n : max;
}

bool plex_set_server(const char *id) {
	for (int i = 0; i < found_count; i++) {
		if (strcmp(found[i].s.id, id) != 0) {
			continue;
		}
		pthread_mutex_lock(&lock);
		snprintf(S.server_id, sizeof(S.server_id), "%.63s", found[i].s.id);
		snprintf(S.server_name, sizeof(S.server_name), "%.95s", found[i].s.name);
		snprintf(S.server_token, sizeof(S.server_token), "%.127s", found[i].token);
		snprintf(S.conns, sizeof(S.conns), "%.1199s", found[i].conns);
		S.library[0] = S.library_name[0] = '\0';
		base[0] = '\0';
		session_save();
		pthread_mutex_unlock(&lock);
		return true;
	}
	return false;
}

int plex_libraries(plex_library_t *out, int max) {
	char *body = NULL;
	if (!server_get("/library/sections", &body)) {
		return -1;
	}
	json_doc_t doc;
	if (!json_parse(body, &doc)) {
		free(body);
		last_err = "msrv_server_error";
		return -1;
	}
	int dirs = json_path(&doc, json_root(&doc), "MediaContainer.Directory");
	int n = 0;
	for (int i = 0; i < json_len(&doc, dirs) && n < max; i++) {
		int d = json_at(&doc, dirs, i);
		char type[24] = "";
		json_obj_str(&doc, d, "type", type, sizeof(type));
		if (strcmp(type, "artist") != 0) {
			continue;
		}
		json_obj_str(&doc, d, "key", out[n].id, sizeof(out[n].id));
		json_obj_str(&doc, d, "title", out[n].name, sizeof(out[n].name));
		n++;
	}
	json_free(&doc);
	free(body);
	return n;
}

void plex_set_library(const char *id, const char *name) {
	pthread_mutex_lock(&lock);
	snprintf(S.library, sizeof(S.library), "%s", id ? id : "");
	snprintf(S.library_name, sizeof(S.library_name), "%s", name ? name : "");
	session_save();
	pthread_mutex_unlock(&lock);
}

// ---------------------------------------------------------------------------
// msrv_ops_t
// ---------------------------------------------------------------------------

static bool px_ready(void) {
	pthread_mutex_lock(&lock);
	bool ready = S.account_token[0] && S.server_id[0] && S.library[0];
	pthread_mutex_unlock(&lock);
	return ready;
}

static const char *px_last_error(void) { return last_err; }

static void lower(char *s) {
	for (; *s; s++) {
		*s = (char)(*s >= 'A' && *s <= 'Z' ? *s + 32 : *s);
	}
}

static void read_item(const json_doc_t *doc, int it, msrv_item_kind_t kind, msrv_item_t *m) {
	memset(m, 0, sizeof(*m));
	m->kind = kind;
	json_obj_str(doc, it, "ratingKey", m->id, sizeof(m->id));
	json_obj_str(doc, it, "title", m->title, sizeof(m->title));
	// Loved, as Plexamp does a favourite: rated 10.
	m->favourite = json_double(doc, json_get(doc, it, "userRating"), 0) >= 10.0;
	switch (kind) {
	case MSRV_ITEM_TRACK: {
		// The track's own artist when it has one ("originalTitle"), else the
		// album artist.
		if (!json_obj_str(doc, it, "originalTitle", m->artist, sizeof(m->artist)) || !m->artist[0]) {
			json_obj_str(doc, it, "grandparentTitle", m->artist, sizeof(m->artist));
		}
		json_obj_str(doc, it, "parentTitle", m->album, sizeof(m->album));
		json_obj_str(doc, it, "parentRatingKey", m->album_id, sizeof(m->album_id));
		m->number = (int)json_obj_long(doc, it, "index", 0);
		m->duration = (int)(json_obj_long(doc, it, "duration", 0) / 1000);
		int media = json_path(doc, it, "Media.0");
		json_obj_str(doc, media, "container", m->ext, sizeof(m->ext));
		lower(m->ext);
		if (strcmp(m->ext, "mp4") == 0) {
			snprintf(m->ext, sizeof(m->ext), "m4a");
		}
		json_obj_str(doc, json_path(doc, media, "Part.0"), "key", m->media, sizeof(m->media));
		if (!json_obj_str(doc, it, "parentThumb", m->cover, sizeof(m->cover)) || !m->cover[0]) {
			json_obj_str(doc, it, "thumb", m->cover, sizeof(m->cover));
		}
		return;
	}
	case MSRV_ITEM_ALBUM:
		json_obj_str(doc, it, "parentTitle", m->artist, sizeof(m->artist));
		m->year = (int)json_obj_long(doc, it, "year", 0);
		break;
	case MSRV_ITEM_PLAYLIST:
		m->number = (int)json_obj_long(doc, it, "leafCount", 0);
		m->smart = json_obj_bool(doc, it, "smart", false);
		if (json_obj_str(doc, it, "composite", m->cover, sizeof(m->cover)) && m->cover[0]) {
			return;
		}
		break;
	case MSRV_ITEM_ARTIST:
		break;
	}
	json_obj_str(doc, it, "thumb", m->cover, sizeof(m->cover));
}

static bool px_list(msrv_list_t kind, const char *arg, int offset, int limit, msrv_item_t *out, int *count,
					bool *more) {
	char lib[MSRV_ID_MAX], path[1024], q[300] = "";
	*count = 0;
	*more = false;
	pthread_mutex_lock(&lock);
	snprintf(lib, sizeof(lib), "%s", S.library);
	pthread_mutex_unlock(&lock);
	if (arg) {
		http_url_encode(arg, q, sizeof(q));
	}
	msrv_item_kind_t ik = MSRV_ITEM_TRACK;
	switch (kind) {
	case MSRV_L_ARTISTS:
		snprintf(path, sizeof(path), "/library/sections/%s/all?type=8&sort=titleSort", lib);
		ik = MSRV_ITEM_ARTIST;
		break;
	case MSRV_L_ALBUMS:
		snprintf(path, sizeof(path), "/library/sections/%s/all?type=9&sort=titleSort", lib);
		ik = MSRV_ITEM_ALBUM;
		break;
	case MSRV_L_RECENT:
		snprintf(path, sizeof(path), "/library/sections/%s/all?type=9&sort=addedAt:desc", lib);
		ik = MSRV_ITEM_ALBUM;
		break;
	case MSRV_L_FAV_ALBUMS:
		snprintf(path, sizeof(path), "/library/sections/%s/all?type=9&userRating=10&sort=titleSort", lib);
		ik = MSRV_ITEM_ALBUM;
		break;
	case MSRV_L_ARTIST_ALBUMS:
		snprintf(path, sizeof(path), "/library/metadata/%s/children?sort=year:desc", q);
		ik = MSRV_ITEM_ALBUM;
		break;
	case MSRV_L_ALBUM_TRACKS:
		snprintf(path, sizeof(path), "/library/metadata/%s/children", q);
		break;
	case MSRV_L_PLAYLISTS:
		snprintf(path, sizeof(path), "/playlists?playlistType=audio");
		ik = MSRV_ITEM_PLAYLIST;
		break;
	case MSRV_L_PLAYLIST_TRACKS:
		snprintf(path, sizeof(path), "/playlists/%s/items?", q);
		break;
	case MSRV_L_FAV_TRACKS:
		snprintf(path, sizeof(path), "/library/sections/%s/all?type=10&userRating=10&sort=titleSort", lib);
		break;
	case MSRV_L_MOST_PLAYED:
		snprintf(path, sizeof(path), "/library/sections/%s/all?type=10&viewCount>>=1&sort=viewCount:desc", lib);
		break;
	case MSRV_L_SEARCH_TRACKS:
	case MSRV_L_SEARCH_ALBUMS:
	case MSRV_L_SEARCH_ARTISTS: {
		int type = kind == MSRV_L_SEARCH_TRACKS ? 10 : kind == MSRV_L_SEARCH_ALBUMS ? 9 : 8;
		ik = type == 10 ? MSRV_ITEM_TRACK : type == 9 ? MSRV_ITEM_ALBUM : MSRV_ITEM_ARTIST;
		snprintf(path, sizeof(path), "/library/sections/%s/search?type=%d&query=%s", lib, type, q);
		break;
	}
	}
	size_t n = strlen(path);
	snprintf(path + n, sizeof(path) - n, "%sX-Plex-Container-Start=%d&X-Plex-Container-Size=%d",
			 path[n - 1] == '?' ? "" : (strchr(path, '?') ? "&" : "?"), offset, limit);

	char *body = NULL;
	if (!server_get(path, &body)) {
		return false;
	}
	json_doc_t doc;
	if (!json_parse(body, &doc)) {
		free(body);
		last_err = "msrv_server_error";
		return false;
	}
	int mc = json_get(&doc, json_root(&doc), "MediaContainer");
	int arr = json_get(&doc, mc, "Metadata");
	int got = json_len(&doc, arr);
	for (int i = 0; i < got && i < limit; i++) {
		read_item(&doc, json_at(&doc, arr, i), ik, &out[i]);
	}
	*count = got < limit ? got : limit;
	long total = json_obj_long(&doc, mc, "totalSize", -1);
	*more = total >= 0 ? offset + *count < total : *count == limit;
	if (kind == MSRV_L_MOST_PLAYED && offset + *count >= 100) {
		*more = false;
	}
	json_free(&doc);
	free(body);
	return true;
}

static void px_expected_ext(const msrv_item_t *t, char *ext, size_t ext_size) {
	pthread_mutex_lock(&lock);
	int quality = S.quality;
	pthread_mutex_unlock(&lock);
	snprintf(ext, ext_size, "%s", quality <= 0 && t->ext[0] && t->media[0] ? t->ext : "mp3");
}

static bool url_for(const msrv_item_t *t, bool download, char *url, size_t url_size, char *ext, size_t ext_size) {
	char at[200], token[128], cid[40];
	int quality;
	if (!pick_base(at, sizeof(at))) {
		return false;
	}
	pthread_mutex_lock(&lock);
	snprintf(token, sizeof(token), "%s", S.server_token);
	snprintf(cid, sizeof(cid), "%s", S.client_id);
	quality = download ? S.dl_quality : S.quality;
	pthread_mutex_unlock(&lock);

	snprintf(ext, ext_size, "%s", quality <= 0 && t->ext[0] && t->media[0] ? t->ext : "mp3");
	if (quality <= 0 && t->media[0] && t->ext[0]) {
		snprintf(url, url_size, "%s%s?X-Plex-Token=%s", at, t->media, token);
		return true;
	}
	// MP3 through the universal transcoder (see jellyfin.c for why MP3).
	char session[20];
	snprintf(session, sizeof(session), "%08lx%04x", (unsigned long)time(NULL), (unsigned)(rand() & 0xffff));
	snprintf(url, url_size,
			 "%s/music/:/transcode/universal/start.mp3?path=%%2Flibrary%%2Fmetadata%%2F%s&mediaIndex=0&partIndex=0"
			 "&protocol=http&directPlay=0&directStream=0&musicBitrate=%d&session=%s&X-Plex-Session-Identifier=%s"
			 "&X-Plex-Client-Identifier=%s&X-Plex-Product=Sonix%%20Plorp&X-Plex-Platform=" PLATFORM
			 "&X-Plex-Token=%s",
			 at, t->id, quality > 0 ? quality : 320, session, session, cid, token);
	return true;
}

static bool px_stream_url(const msrv_item_t *t, char *url, size_t url_size, char *ext, size_t ext_size) {
	return url_for(t, false, url, url_size, ext, ext_size);
}

static bool px_download_url(const msrv_item_t *t, char *url, size_t url_size, char *ext, size_t ext_size) {
	return url_for(t, true, url, url_size, ext, ext_size);
}

static int px_transcode_kbps(void) {
	pthread_mutex_lock(&lock);
	int q = S.quality;
	pthread_mutex_unlock(&lock);
	return q > 0 ? q : 0;
}

static bool px_cover_url(const char *cover, int px, char *url, size_t url_size) {
	if (!cover || !cover[0]) {
		return false;
	}
	char at[200], token[128], enc[300];
	pthread_mutex_lock(&lock);
	snprintf(at, sizeof(at), "%s", base);
	snprintf(token, sizeof(token), "%s", S.server_token);
	pthread_mutex_unlock(&lock);
	if (!at[0]) {
		return false; // never probed from here: this runs on the interface thread
	}
	http_url_encode(cover, enc, sizeof(enc));
	snprintf(url, url_size, "%s/photo/:/transcode?width=%d&height=%d&minSize=1&upscale=1&url=%s&X-Plex-Token=%s", at,
			 px, px, enc, token);
	return true;
}

// ---------------------------------------------------------------------------
// What plays, favourites, playlists (as Muse+ does them: plorpOS plex.c)
// ---------------------------------------------------------------------------

// Plex counts the play itself from a timeline past 90%; msrvsync sends one the
// moment it crosses, and never a separate scrobble while online (that counted
// twice). Nor a "stopped" between two Plex tracks: it ends the user's
// transcode on the server, the next track's included (plorpos-1lw.13).
static bool px_timeline(const char *id, const char *state, long at_ms, long len_ms) {
	char path[400];
	snprintf(path, sizeof(path),
			 "/:/timeline?ratingKey=%s&key=%%2Flibrary%%2Fmetadata%%2F%s&state=%s&time=%ld&duration=%ld"
			 "&identifier=com.plexapp.plugins.library",
			 id, id, state, at_ms, len_ms);
	return server_req("GET", path, NULL, NULL);
}

// A play made offline: no timeline went for it, so Plex counts this once.
static bool px_scrobble(const char *id) {
	char path[200];
	int status = 0;
	snprintf(path, sizeof(path), "/:/scrobble?identifier=com.plexapp.plugins.library&key=%s", id);
	return server_req("GET", path, NULL, &status) || status == 404;
}

static bool px_set_favourite(const char *id, bool album, bool on) {
	(void)album;
	char path[200];
	snprintf(path, sizeof(path), "/:/rate?key=%s&identifier=com.plexapp.plugins.library&rating=%d", id, on ? 10 : -1);
	return server_req("PUT", path, NULL, NULL);
}

static bool px_get_favourite(const char *id, bool *on) {
	char path[120], *body = NULL;
	snprintf(path, sizeof(path), "/library/metadata/%s", id);
	if (!server_get(path, &body)) {
		return false;
	}
	json_doc_t doc;
	bool known = false;
	if (json_parse(body, &doc)) {
		int it = json_path(&doc, json_root(&doc), "MediaContainer.Metadata.0");
		known = it >= 0;
		*on = json_double(&doc, json_get(&doc, it, "userRating"), 0) >= 10.0;
		json_free(&doc);
	}
	free(body);
	return known;
}

// "server://<machine>/com.plexapp.plugins.library/library/metadata/<id>",
// encoded, for a playlist's uri= parameter.
static void pl_uri(const char *track_id, char *out, size_t size) {
	char machine[64], raw[300];
	pthread_mutex_lock(&lock);
	snprintf(machine, sizeof(machine), "%s", S.server_id);
	pthread_mutex_unlock(&lock);
	snprintf(raw, sizeof(raw), "server://%s/com.plexapp.plugins.library/library/metadata/%s", machine, track_id);
	http_url_encode(raw, out, size);
}

static bool px_pl_create(const char *name, const char *track_id, char *id_out, size_t id_size) {
	char title[400], uri[500], path[1000], *body = NULL;
	http_url_encode(name, title, sizeof(title));
	pl_uri(track_id, uri, sizeof(uri));
	snprintf(path, sizeof(path), "/playlists?type=audio&smart=0&title=%s&uri=%s", title, uri);
	id_out[0] = '\0';
	if (server_req("POST", path, &body, NULL) && body) {
		json_doc_t doc;
		if (json_parse(body, &doc)) {
			json_str(&doc, json_path(&doc, json_root(&doc), "MediaContainer.Metadata.0.ratingKey"), id_out, id_size);
			json_free(&doc);
		}
	}
	free(body);
	return id_out[0] != '\0';
}

static bool px_pl_add(const char *playlist_id, const char *track_id) {
	char uri[500], path[700];
	pl_uri(track_id, uri, sizeof(uri));
	snprintf(path, sizeof(path), "/playlists/%s/items?uri=%s", playlist_id, uri);
	return server_req("PUT", path, NULL, NULL);
}

// By the entry's playlistItemID, found by reading the playlist.
static bool px_pl_remove(const char *playlist_id, const char *track_id) {
	char path[200], entry[32] = "", *body = NULL;
	snprintf(path, sizeof(path), "/playlists/%s/items", playlist_id);
	if (!server_get(path, &body)) {
		return false;
	}
	json_doc_t doc;
	if (json_parse(body, &doc)) {
		int items = json_path(&doc, json_root(&doc), "MediaContainer.Metadata");
		for (int i = 0; i < json_len(&doc, items) && !entry[0]; i++) {
			int it = json_at(&doc, items, i);
			char key[MSRV_ID_MAX] = "";
			json_obj_str(&doc, it, "ratingKey", key, sizeof(key));
			if (strcmp(key, track_id) == 0) {
				long item = json_obj_long(&doc, it, "playlistItemID", 0);
				if (item > 0) {
					snprintf(entry, sizeof(entry), "%ld", item);
				}
			}
		}
		json_free(&doc);
	}
	free(body);
	if (!entry[0]) {
		return true; // not there (any more)
	}
	snprintf(path, sizeof(path), "/playlists/%s/items/%s", playlist_id, entry);
	return server_req("DELETE", path, NULL, NULL);
}

static bool px_pl_rename(const char *playlist_id, const char *name) {
	char title[400], path[500];
	http_url_encode(name, title, sizeof(title));
	snprintf(path, sizeof(path), "/playlists/%s?title=%s", playlist_id, title);
	return server_req("PUT", path, NULL, NULL);
}

static bool px_pl_delete(const char *playlist_id) {
	char path[120];
	snprintf(path, sizeof(path), "/playlists/%s", playlist_id);
	return server_req("DELETE", path, NULL, NULL);
}

// The server owner can forbid downloads ("allowSync": false on the server's
// root). Refused then, as Muse+ does. Not said at all: allowed.
static bool px_downloads_allowed(void) {
	char *body = NULL;
	if (!server_get("/", &body)) {
		return false;
	}
	bool allowed = true;
	json_doc_t doc;
	if (json_parse(body, &doc)) {
		int mc = json_get(&doc, json_root(&doc), "MediaContainer");
		allowed = json_obj_bool(&doc, mc, "allowSync", true);
		json_free(&doc);
	}
	free(body);
	if (!allowed) {
		last_err = "msrv_downloads_not_allowed";
	}
	return allowed;
}

const msrv_ops_t plex_ops = {
	.tag = "plex",
	.name_key = "plex",
	.ready = px_ready,
	.list = px_list,
	.stream_url = px_stream_url,
	.expected_ext = px_expected_ext,
	.transcode_kbps = px_transcode_kbps,
	.cover_url = px_cover_url,
	.last_error = px_last_error,
	.timeline = px_timeline,
	.timeline_ms = 5000,
	.scrobble = px_scrobble,
	.set_favourite = px_set_favourite,
	.get_favourite = px_get_favourite,
	.pl_create = px_pl_create,
	.pl_add = px_pl_add,
	.pl_remove = px_pl_remove,
	.pl_rename = px_pl_rename,
	.pl_delete = px_pl_delete,
	.folder = "Plex",
	.downloads_allowed = px_downloads_allowed,
	.download_url = px_download_url,
};
