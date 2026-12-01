#define _GNU_SOURCE 1

#include "jellyfin.h"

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

#define CLIENT_NAME "Sonix Plorp"
#define CLIENT_VERSION "0.1"
#define DEVICE_NAME "HiBy R1"

#define TIMEOUT 15
#define PROBE_TIMEOUT 3
#define BODY_MAX (2 * 1024 * 1024)
// A base that answered is used without asking again for this long; a request
// that fails on it drops it at once.
#define BASE_TTL_SECS 300

// ---------------------------------------------------------------------------
// The session file
//
// Next to the settings, not inside them: the settings store belongs to the
// interface thread, and signing in finishes on a worker. Tidal does the same
// (tidal_session.ini). Written whole, through a temporary file.
// ---------------------------------------------------------------------------

typedef struct {
	char server[160];
	char tailnet[160];
	char server_id[64];
	char server_name[96];
	char device_id[40];
	char token[128];
	char user_id[64];
	char user[96];
	char library[MSRV_ID_MAX];
	char library_name[96];
	int quality;
	int dl_quality; // downloads: 0 = original, else MP3 kbps
} session_t;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static session_t S;
static char base[200];	  // the address that answered last, "" when none
static time_t base_at;	  // when it did
static char qc_secret[128];
static __thread const char *last_err;

static void session_path(char *out, size_t size) {
	const char *cfg = config_path();
	const char *slash = cfg ? strrchr(cfg, '/') : NULL;
	if (slash) {
		snprintf(out, size, "%.*s/jellyfin_session.ini", (int)(slash - cfg), cfg);
	} else {
		snprintf(out, size, "jellyfin_session.ini");
	}
}

#define FIELDS(X)                                                                                                      \
	X(server) X(tailnet) X(server_id) X(server_name) X(device_id) X(token) X(user_id) X(user) X(library)            \
		X(library_name)

static void session_load(void) {
	char path[512];
	session_path(path, sizeof(path));
	FILE *f = fopen(path, "r");
	if (!f) {
		return;
	}
	char line[512];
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

// "host:port", "http://host:port/" or "https://host" -> "http://host:port"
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

static void auth_header(char *out, size_t size, const char *token) {
	char dev[40];
	pthread_mutex_lock(&lock);
	snprintf(dev, sizeof(dev), "%s", S.device_id);
	pthread_mutex_unlock(&lock);
	snprintf(out, size,
			 "Authorization: MediaBrowser Client=\"" CLIENT_NAME "\", Device=\"" DEVICE_NAME
			 "\", DeviceId=\"%s\", Version=\"" CLIENT_VERSION "\"%s%s%s\r\n"
			 "Accept: application/json\r\n",
			 dev, token && token[0] ? ", Token=\"" : "", token && token[0] ? token : "",
			 token && token[0] ? "\"" : "");
}

// One request to one base. `status` gets the code.
static bool request_at(const char *at, const char *method, const char *path, const char *json_body, bool with_token,
					   char **out, int timeout, int *status) {
	char url[1024], headers[600], token[128];
	pthread_mutex_lock(&lock);
	snprintf(token, sizeof(token), "%s", with_token ? S.token : "");
	pthread_mutex_unlock(&lock);
	snprintf(url, sizeof(url), "%s%s", at, path);
	auth_header(headers, sizeof(headers), token);
	// A POST always carries a body, if only an empty one: without it http.c
	// sends no Content-Length, and Jellyfin's server answers 411.
	bool post = method && strcmp(method, "GET") != 0;
	const char *b = json_body ? json_body : post ? "" : NULL;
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
	return http_request(url, &req, out, &len, BODY_MAX, timeout, status);
}

// Does `at` answer as the server this session belongs to?
static bool probe_at(const char *at, char *id, size_t id_size, char *name, size_t name_size) {
	char *body = NULL;
	int status = 0;
	if (!request_at(at, "GET", "/System/Info/Public", NULL, false, &body, PROBE_TIMEOUT, &status) || status != 200) {
		free(body);
		return false;
	}
	json_doc_t doc;
	bool ok = json_parse(body, &doc);
	if (ok) {
		int root = json_root(&doc);
		ok = json_obj_str(&doc, root, "Id", id, id_size) && id[0];
		if (name) {
			json_obj_str(&doc, root, "ServerName", name, name_size);
		}
		json_free(&doc);
	}
	free(body);
	return ok;
}

// The base to use: the cached one while fresh, else the home address, else
// the second one -- each only if it is the same server.
static bool pick_base(char *out, size_t size) {
	char server[160], tailnet[160], want_id[64];
	pthread_mutex_lock(&lock);
	if (base[0] && time(NULL) - base_at < BASE_TTL_SECS) {
		snprintf(out, size, "%s", base);
		pthread_mutex_unlock(&lock);
		return true;
	}
	normalise(S.server, server, sizeof(server));
	normalise(S.tailnet, tailnet, sizeof(tailnet));
	snprintf(want_id, sizeof(want_id), "%s", S.server_id);
	pthread_mutex_unlock(&lock);

	const char *tries[2] = {server, tailnet};
	for (int i = 0; i < 2; i++) {
		char id[64] = "";
		if (!tries[i][0] || !probe_at(tries[i], id, sizeof(id), NULL, 0)) {
			continue;
		}
		if (want_id[0] && strcmp(id, want_id) != 0) {
			fprintf(stderr, "jellyfin: %s is another server (%s), skipped\n", tries[i], id);
			continue;
		}
		pthread_mutex_lock(&lock);
		snprintf(base, sizeof(base), "%s", tries[i]);
		base_at = time(NULL);
		pthread_mutex_unlock(&lock);
		snprintf(out, size, "%s", tries[i]);
		printf("jellyfin: using %s\n", tries[i]);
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

// A request to the server, wherever it answers. A transport failure drops the
// base and tries once more, so a player that just left home finds the second
// address on the next call.
static bool request(const char *method, const char *path, const char *json_body, char **out, int *status) {
	for (int attempt = 0; attempt < 2; attempt++) {
		char at[200];
		if (!pick_base(at, sizeof(at))) {
			return false;
		}
		char *body = NULL;
		if (request_at(at, method, path, json_body, true, &body, TIMEOUT, status)) {
			if (*status == 401) {
				free(body);
				last_err = "msrv_signed_out";
				return false;
			}
			if (*status >= 400) {
				free(body);
				last_err = "msrv_server_error";
				return false;
			}
			*out = body;
			return true;
		}
		free(body);
		drop_base();
	}
	last_err = "msrv_unreachable";
	return false;
}

static bool get_json(const char *path, char **body, json_doc_t *doc) {
	int status = 0;
	*body = NULL;
	if (!request("GET", path, NULL, body, &status)) {
		return false;
	}
	if (!json_parse(*body, doc)) {
		free(*body);
		*body = NULL;
		last_err = "msrv_server_error";
		return false;
	}
	return true;
}

// ---------------------------------------------------------------------------
// Setup
// ---------------------------------------------------------------------------

void jellyfin_init(void) {
	pthread_mutex_lock(&lock);
	memset(&S, 0, sizeof(S));
	S.quality = 192;
	S.dl_quality = 192;
	session_load();
	if (!S.device_id[0]) {
		// A stable id for this player, so the server lists it as one device
		// across sign-ins.
		srand((unsigned)time(NULL) ^ (unsigned)getpid());
		for (int i = 0; i < 32; i++) {
			S.device_id[i] = "0123456789abcdef"[rand() % 16];
		}
		S.device_id[32] = '\0';
		session_save();
	}
	pthread_mutex_unlock(&lock);
}

void jellyfin_info(jellyfin_info_t *out) {
	memset(out, 0, sizeof(*out));
	pthread_mutex_lock(&lock);
	snprintf(out->server, sizeof(out->server), "%s", S.server);
	snprintf(out->tailnet, sizeof(out->tailnet), "%s", S.tailnet);
	snprintf(out->server_name, sizeof(out->server_name), "%s", S.server_name);
	snprintf(out->user, sizeof(out->user), "%s", S.user);
	snprintf(out->library_name, sizeof(out->library_name), "%s", S.library_name);
	out->quality = S.quality;
	out->dl_quality = S.dl_quality;
	out->signed_in = S.token[0] != '\0';
	pthread_mutex_unlock(&lock);
}

void jellyfin_set_server(const char *server) {
	pthread_mutex_lock(&lock);
	if (strcmp(S.server, server) != 0) {
		snprintf(S.server, sizeof(S.server), "%s", server);
		S.server_id[0] = S.server_name[0] = '\0';
		S.token[0] = S.user_id[0] = S.user[0] = '\0';
		S.library[0] = S.library_name[0] = '\0';
		base[0] = '\0';
		session_save();
	}
	pthread_mutex_unlock(&lock);
}

void jellyfin_set_tailnet(const char *tailnet) {
	pthread_mutex_lock(&lock);
	snprintf(S.tailnet, sizeof(S.tailnet), "%s", tailnet);
	base[0] = '\0';
	session_save();
	pthread_mutex_unlock(&lock);
}

void jellyfin_set_quality(int kbps) {
	pthread_mutex_lock(&lock);
	S.quality = kbps;
	session_save();
	pthread_mutex_unlock(&lock);
}

void jellyfin_set_download_quality(int kbps) {
	pthread_mutex_lock(&lock);
	S.dl_quality = kbps;
	session_save();
	pthread_mutex_unlock(&lock);
}

bool jellyfin_probe(char *name, size_t name_size) {
	char server[160], tailnet[160], id[64] = "";
	pthread_mutex_lock(&lock);
	normalise(S.server, server, sizeof(server));
	normalise(S.tailnet, tailnet, sizeof(tailnet));
	pthread_mutex_unlock(&lock);
	const char *at = NULL;
	if (server[0] && probe_at(server, id, sizeof(id), name, name_size)) {
		at = server;
	} else if (tailnet[0] && probe_at(tailnet, id, sizeof(id), name, name_size)) {
		at = tailnet;
	}
	if (!at) {
		last_err = "msrv_unreachable";
		return false;
	}
	pthread_mutex_lock(&lock);
	snprintf(S.server_id, sizeof(S.server_id), "%s", id);
	snprintf(S.server_name, sizeof(S.server_name), "%s", name);
	snprintf(base, sizeof(base), "%s", at);
	base_at = time(NULL);
	session_save();
	pthread_mutex_unlock(&lock);
	return true;
}

// Reads AccessToken and User out of an authentication answer and keeps them.
static bool take_auth(const char *body) {
	json_doc_t doc;
	if (!json_parse(body, &doc)) {
		return false;
	}
	int root = json_root(&doc);
	char token[128] = "", uid[64] = "", user[96] = "";
	json_obj_str(&doc, root, "AccessToken", token, sizeof(token));
	int u = json_get(&doc, root, "User");
	json_obj_str(&doc, u, "Id", uid, sizeof(uid));
	json_obj_str(&doc, u, "Name", user, sizeof(user));
	json_free(&doc);
	if (!token[0] || !uid[0]) {
		return false;
	}
	pthread_mutex_lock(&lock);
	snprintf(S.token, sizeof(S.token), "%s", token);
	snprintf(S.user_id, sizeof(S.user_id), "%s", uid);
	snprintf(S.user, sizeof(S.user), "%s", user);
	S.library[0] = S.library_name[0] = '\0';
	session_save();
	pthread_mutex_unlock(&lock);
	printf("jellyfin: signed in as %s\n", user);
	return true;
}

bool jellyfin_qc_begin(char *code, size_t code_size) {
	char *body = NULL;
	int status = 0;
	code[0] = '\0';
	if (!request("POST", "/QuickConnect/Initiate", NULL, &body, &status) || status != 200) {
		free(body);
		if (status == 401 || status == 403) {
			last_err = "jellyfin_qc_disabled";
		}
		return false;
	}
	json_doc_t doc;
	bool ok = json_parse(body, &doc);
	if (ok) {
		int root = json_root(&doc);
		pthread_mutex_lock(&lock);
		json_obj_str(&doc, root, "Secret", qc_secret, sizeof(qc_secret));
		pthread_mutex_unlock(&lock);
		json_obj_str(&doc, root, "Code", code, code_size);
		json_free(&doc);
	}
	free(body);
	return ok && code[0];
}

bool jellyfin_qc_poll(bool *failed) {
	char secret[128], path[256], enc[200];
	*failed = false;
	pthread_mutex_lock(&lock);
	snprintf(secret, sizeof(secret), "%s", qc_secret);
	pthread_mutex_unlock(&lock);
	if (!secret[0]) {
		*failed = true;
		return false;
	}
	http_url_encode(secret, enc, sizeof(enc));
	snprintf(path, sizeof(path), "/QuickConnect/Connect?secret=%s", enc);
	char *body = NULL;
	int status = 0;
	if (!request("GET", path, NULL, &body, &status)) {
		free(body);
		*failed = status >= 400; // an expired code answers 404
		return false;
	}
	json_doc_t doc;
	bool approved = false;
	if (json_parse(body, &doc)) {
		approved = json_obj_bool(&doc, json_root(&doc), "Authenticated", false);
		json_free(&doc);
	}
	free(body);
	if (!approved) {
		return false;
	}
	char req[200];
	snprintf(req, sizeof(req), "{\"Secret\":\"%s\"}", secret);
	body = NULL;
	if (!request("POST", "/Users/AuthenticateWithQuickConnect", req, &body, &status) || !take_auth(body)) {
		free(body);
		*failed = true;
		last_err = "msrv_sign_in_failed";
		return false;
	}
	free(body);
	return true;
}

// JSON string escaping for the two user-typed fields.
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

bool jellyfin_login_password(const char *user, const char *password) {
	char u[200], p[400], req[700];
	json_escape(user, u, sizeof(u));
	json_escape(password, p, sizeof(p));
	snprintf(req, sizeof(req), "{\"Username\":\"%s\",\"Pw\":\"%s\"}", u, p);
	char *body = NULL;
	int status = 0;
	bool ok = request("POST", "/Users/AuthenticateByName", req, &body, &status) && status == 200 && take_auth(body);
	free(body);
	if (!ok) {
		last_err = status == 401 ? "msrv_wrong_password" : (last_err ? last_err : "msrv_sign_in_failed");
	}
	return ok;
}

void jellyfin_logout(void) {
	char *body = NULL;
	int status = 0;
	// Best effort: the token goes whether the server heard or not.
	if (request("POST", "/Sessions/Logout", NULL, &body, &status)) {
		free(body);
	}
	pthread_mutex_lock(&lock);
	S.token[0] = S.user_id[0] = S.user[0] = '\0';
	S.library[0] = S.library_name[0] = '\0';
	session_save();
	pthread_mutex_unlock(&lock);
}

int jellyfin_libraries(jellyfin_library_t *out, int max) {
	char path[200], uid[64];
	pthread_mutex_lock(&lock);
	snprintf(uid, sizeof(uid), "%s", S.user_id);
	pthread_mutex_unlock(&lock);
	snprintf(path, sizeof(path), "/UserViews?userId=%s", uid);
	char *body;
	json_doc_t doc;
	if (!get_json(path, &body, &doc)) {
		return -1;
	}
	int items = json_get(&doc, json_root(&doc), "Items");
	int n = 0, first = 0;
	jellyfin_library_t found[JELLYFIN_MAX_LIBRARIES];
	for (int i = 0; i < json_len(&doc, items) && n < JELLYFIN_MAX_LIBRARIES; i++) {
		int it = json_at(&doc, items, i);
		char type[32] = "";
		json_obj_str(&doc, it, "CollectionType", type, sizeof(type));
		if (strcasecmp(type, "music") != 0) {
			continue;
		}
		json_obj_str(&doc, it, "Id", found[n].id, sizeof(found[n].id));
		json_obj_str(&doc, it, "Name", found[n].name, sizeof(found[n].name));
		n++;
	}
	json_free(&doc);
	free(body);

	int count = 0;
	if (n >= 2 && max > 0) {
		out[0].id[0] = '\0';
		out[0].name[0] = '\0'; // "all music": the page names it
		count = first = 1;
	}
	for (int i = 0; i < n && count < max; i++) {
		out[count++] = found[i];
	}
	(void)first;
	return count;
}

void jellyfin_set_library(const char *id, const char *name) {
	pthread_mutex_lock(&lock);
	snprintf(S.library, sizeof(S.library), "%s", id ? id : "");
	snprintf(S.library_name, sizeof(S.library_name), "%s", name ? name : "");
	// "chosen" even when it is all music: a library row exists to say so.
	if (!S.library_name[0]) {
		snprintf(S.library_name, sizeof(S.library_name), "*");
	}
	session_save();
	pthread_mutex_unlock(&lock);
}

// ---------------------------------------------------------------------------
// msrv_ops_t
// ---------------------------------------------------------------------------

static bool jf_ready(void) {
	pthread_mutex_lock(&lock);
	bool ready = S.token[0] && S.user_id[0] && S.library_name[0];
	pthread_mutex_unlock(&lock);
	return ready;
}

static const char *jf_last_error(void) { return last_err; }

static int ticks_to_secs(long long ticks) { return (int)(ticks / 10000000LL); }

static void read_item(const json_doc_t *doc, int it, msrv_item_kind_t kind, msrv_item_t *m) {
	memset(m, 0, sizeof(*m));
	m->kind = kind;
	json_obj_str(doc, it, "Id", m->id, sizeof(m->id));
	json_obj_str(doc, it, "Name", m->title, sizeof(m->title));
	int user_data = json_get(doc, it, "UserData");
	m->favourite = user_data >= 0 && json_obj_bool(doc, user_data, "IsFavorite", false);
	char tag[48] = "";
	switch (kind) {
	case MSRV_ITEM_TRACK: {
		json_obj_str(doc, it, "Album", m->album, sizeof(m->album));
		json_obj_str(doc, it, "AlbumId", m->album_id, sizeof(m->album_id));
		if (!json_obj_str(doc, it, "AlbumArtist", m->artist, sizeof(m->artist)) || !m->artist[0]) {
			json_str(doc, json_path(doc, it, "Artists.0"), m->artist, sizeof(m->artist));
		}
		// The track's own artist reads better in a list of one album's
		// tracks than the album artist ("Various Artists").
		char first[128] = "";
		if (json_str(doc, json_path(doc, it, "Artists.0"), first, sizeof(first)) && first[0]) {
			snprintf(m->artist, sizeof(m->artist), "%s", first);
		}
		m->number = (int)json_obj_long(doc, it, "IndexNumber", 0);
		m->duration = ticks_to_secs(json_obj_llong(doc, it, "RunTimeTicks", 0));
		json_obj_str(doc, it, "Container", m->ext, sizeof(m->ext));
		// The album's picture: tracks rarely carry their own.
		if (json_obj_str(doc, it, "AlbumPrimaryImageTag", tag, sizeof(tag)) && tag[0] && m->album_id[0]) {
			snprintf(m->cover, sizeof(m->cover), "%s/%s", m->album_id, tag);
		} else if (json_str(doc, json_path(doc, it, "ImageTags.Primary"), tag, sizeof(tag)) && tag[0]) {
			snprintf(m->cover, sizeof(m->cover), "%s/%s", m->id, tag);
		}
		return;
	}
	case MSRV_ITEM_ALBUM:
		json_obj_str(doc, it, "AlbumArtist", m->artist, sizeof(m->artist));
		m->year = (int)json_obj_long(doc, it, "ProductionYear", 0);
		break;
	case MSRV_ITEM_PLAYLIST:
		m->number = (int)json_obj_long(doc, it, "ChildCount", 0);
		break;
	case MSRV_ITEM_ARTIST:
		break;
	}
	if (json_str(doc, json_path(doc, it, "ImageTags.Primary"), tag, sizeof(tag)) && tag[0]) {
		snprintf(m->cover, sizeof(m->cover), "%s/%s", m->id, tag);
	}
}

static bool jf_list(msrv_list_t kind, const char *arg, int offset, int limit, msrv_item_t *out, int *count,
					bool *more) {
	char uid[64], lib[MSRV_ID_MAX], path[1024], q[300] = "", parent[100] = "";
	*count = 0;
	*more = false;
	pthread_mutex_lock(&lock);
	snprintf(uid, sizeof(uid), "%s", S.user_id);
	snprintf(lib, sizeof(lib), "%s", S.library);
	pthread_mutex_unlock(&lock);
	if (arg) {
		http_url_encode(arg, q, sizeof(q));
	}
	if (lib[0]) {
		snprintf(parent, sizeof(parent), "&ParentId=%s", lib);
	}
	const char *items = "/Items?Recursive=true&EnableTotalRecordCount=true&ImageTypeLimit=1";
	const char *track_fields = "&IncludeItemTypes=Audio&Fields=Container";
	msrv_item_kind_t ik = MSRV_ITEM_TRACK;

	switch (kind) {
	case MSRV_L_ARTISTS:
		snprintf(path, sizeof(path), "/Artists/AlbumArtists?userId=%s%s&SortBy=SortName&EnableTotalRecordCount=true",
				 uid, parent);
		ik = MSRV_ITEM_ARTIST;
		break;
	case MSRV_L_SEARCH_ARTISTS:
		snprintf(path, sizeof(path), "/Artists?userId=%s%s&searchTerm=%s&EnableTotalRecordCount=true", uid, parent, q);
		ik = MSRV_ITEM_ARTIST;
		break;
	case MSRV_L_ALBUMS:
	case MSRV_L_RECENT:
	case MSRV_L_FAV_ALBUMS:
	case MSRV_L_SEARCH_ALBUMS:
		snprintf(path, sizeof(path), "%s&userId=%s%s&IncludeItemTypes=MusicAlbum%s%s%s", items, uid, parent,
				 kind == MSRV_L_RECENT ? "&SortBy=DateCreated&SortOrder=Descending" : "&SortBy=SortName",
				 kind == MSRV_L_FAV_ALBUMS ? "&Filters=IsFavorite" : "", kind == MSRV_L_SEARCH_ALBUMS ? "&searchTerm=" : "");
		if (kind == MSRV_L_SEARCH_ALBUMS) {
			strncat(path, q, sizeof(path) - strlen(path) - 1);
		}
		ik = MSRV_ITEM_ALBUM;
		break;
	case MSRV_L_ARTIST_ALBUMS:
		snprintf(path, sizeof(path),
				 "%s&userId=%s&IncludeItemTypes=MusicAlbum&AlbumArtistIds=%s&SortBy=ProductionYear,SortName"
				 "&SortOrder=Descending",
				 items, uid, q);
		ik = MSRV_ITEM_ALBUM;
		break;
	case MSRV_L_ALBUM_TRACKS:
		// Not recursive: an album's tracks are its own children, and on
		// Jellyfin 12.4 Recursive=true made this one request take 6-13 s
		// instead of 0.05 s.
		snprintf(path, sizeof(path),
				 "/Items?EnableTotalRecordCount=true&ImageTypeLimit=1&userId=%s&ParentId=%s%s"
				 "&SortBy=ParentIndexNumber,IndexNumber,SortName",
				 uid, q, track_fields);
		break;
	case MSRV_L_PLAYLISTS:
		snprintf(path, sizeof(path),
				 "%s&userId=%s&IncludeItemTypes=Playlist&MediaTypes=Audio&Fields=ChildCount&SortBy=SortName", items,
				 uid);
		ik = MSRV_ITEM_PLAYLIST;
		break;
	case MSRV_L_PLAYLIST_TRACKS:
		snprintf(path, sizeof(path), "/Playlists/%s/Items?userId=%s&EnableTotalRecordCount=true&Fields=Container", q,
				 uid);
		break;
	case MSRV_L_FAV_TRACKS:
		snprintf(path, sizeof(path), "%s&userId=%s%s%s&Filters=IsFavorite&SortBy=SortName", items, uid, parent,
				 track_fields);
		break;
	case MSRV_L_MOST_PLAYED:
		// No total count and one sort key: 3 s instead of 6 s on 12.4. The list
		// stops at 100 anyway.
		snprintf(path, sizeof(path),
				 "/Items?Recursive=true&EnableTotalRecordCount=false&ImageTypeLimit=1&userId=%s%s%s"
				 "&Filters=IsPlayed&SortBy=PlayCount&SortOrder=Descending",
				 uid, parent, track_fields);
		break;
	case MSRV_L_SEARCH_TRACKS:
		snprintf(path, sizeof(path), "%s&userId=%s%s%s&searchTerm=%s", items, uid, parent, track_fields, q);
		break;
	}
	size_t n = strlen(path);
	snprintf(path + n, sizeof(path) - n, "&StartIndex=%d&Limit=%d", offset, limit);

	char *body;
	json_doc_t doc;
	if (!get_json(path, &body, &doc)) {
		return false;
	}
	int root = json_root(&doc);
	int arr = json_get(&doc, root, "Items");
	int got = json_len(&doc, arr);
	for (int i = 0; i < got && i < limit; i++) {
		read_item(&doc, json_at(&doc, arr, i), ik, &out[i]);
	}
	*count = got < limit ? got : limit;
	long total = json_obj_long(&doc, root, "TotalRecordCount", -1);
	*more = total >= 0 ? offset + *count < total : *count == limit;
	// Most played is a top list, not the whole library.
	if (kind == MSRV_L_MOST_PLAYED && offset + *count >= 100) {
		*more = false;
	}
	json_free(&doc);
	free(body);
	return true;
}

// Jellyfin's Container can be a list ("mov,mp4,m4a,3gp,3g2,mj2"): the name a
// file would have is the one a player recognises.
static void original_ext(const char *container, char *ext, size_t ext_size) {
	if (strstr(container, "m4a")) {
		snprintf(ext, ext_size, "m4a");
		return;
	}
	size_t n = strcspn(container, ",");
	snprintf(ext, ext_size, "%.*s", (int)n, container);
	for (char *c = ext; *c; c++) {
		*c = (char)(*c >= 'A' && *c <= 'Z' ? *c + 32 : *c);
	}
}

static void jf_expected_ext(const msrv_item_t *t, char *ext, size_t ext_size) {
	pthread_mutex_lock(&lock);
	int quality = S.quality;
	pthread_mutex_unlock(&lock);
	if (quality <= 0 && t->ext[0]) {
		original_ext(t->ext, ext, ext_size);
	} else {
		snprintf(ext, ext_size, "mp3");
	}
}

// The address of a track at `quality` (0 = the original file, else MP3 kbps).
static bool url_for(const msrv_item_t *t, bool download, char *url, size_t url_size, char *ext, size_t ext_size) {
	char at[200], token[128], uid[64], dev[40];
	int quality;
	if (!pick_base(at, sizeof(at))) {
		return false;
	}
	pthread_mutex_lock(&lock);
	snprintf(token, sizeof(token), "%s", S.token);
	snprintf(uid, sizeof(uid), "%s", S.user_id);
	snprintf(dev, sizeof(dev), "%s", S.device_id);
	quality = download ? S.dl_quality : S.quality;
	pthread_mutex_unlock(&lock);

	if (quality <= 0 && t->ext[0]) {
		snprintf(url, url_size, "%s/Audio/%s/stream?static=true&ApiKey=%s", at, t->id, token);
		original_ext(t->ext, ext, ext_size);
		return true;
	}
	// MP3, not Opus as on Muse+: this player starts a track while it is still
	// downloading only for FLAC and MP3.
	int kbps = quality > 0 ? quality : 320;
	snprintf(url, url_size,
			 "%s/Audio/%s/universal?UserId=%s&DeviceId=%s&MaxStreamingBitrate=%d&Container=mp3&AudioCodec=mp3"
			 "&TranscodingContainer=mp3&TranscodingProtocol=http&MaxAudioChannels=2&ApiKey=%s",
			 at, t->id, uid, dev, kbps * 1000, token);
	snprintf(ext, ext_size, "mp3");
	return true;
}

static bool jf_stream_url(const msrv_item_t *t, char *url, size_t url_size, char *ext, size_t ext_size) {
	return url_for(t, false, url, url_size, ext, ext_size);
}

static bool jf_download_url(const msrv_item_t *t, char *url, size_t url_size, char *ext, size_t ext_size) {
	return url_for(t, true, url, url_size, ext, ext_size);
}

static int jf_transcode_kbps(void) {
	pthread_mutex_lock(&lock);
	int q = S.quality;
	pthread_mutex_unlock(&lock);
	return q > 0 ? q : 0;
}

static bool jf_cover_url(const char *cover, int px, char *url, size_t url_size) {
	if (!cover || !cover[0]) {
		return false;
	}
	const char *slash = strchr(cover, '/');
	if (!slash) {
		return false;
	}
	// Asked for on the interface thread: the base the lists found is used,
	// never probed for here. No base yet means no list was shown yet either.
	char at[200];
	pthread_mutex_lock(&lock);
	snprintf(at, sizeof(at), "%s", base);
	pthread_mutex_unlock(&lock);
	if (!at[0]) {
		return false;
	}
	snprintf(url, url_size, "%s/Items/%.*s/Images/Primary?fillWidth=%d&fillHeight=%d&quality=90&tag=%s", at,
			 (int)(slash - cover), cover, px, px, slash + 1);
	return true;
}

// ---------------------------------------------------------------------------
// What plays, favourites, playlists (as Muse+ does them: plorpOS jellyfin.c)
// ---------------------------------------------------------------------------

static void user_id(char *out, size_t size) {
	pthread_mutex_lock(&lock);
	snprintf(out, size, "%s", S.user_id);
	pthread_mutex_unlock(&lock);
}

// A request whose answer is not needed: did the server take it?
static bool send(const char *method, const char *path, const char *json_body) {
	char *body = NULL;
	int status = 0;
	bool ok = request(method, path, json_body, &body, &status);
	free(body);
	return ok;
}

// The reports, on msrvsync's worker only: Playing once per track, then
// Progress, then Stopped -- which also counts the play past 90%. msrvsync sends
// no "stopped" between two tracks of this server, so a new track stops the
// last one here.
static char rep_started[MSRV_ID_MAX]; // the track Playing was sent for
static long rep_pos;				  // its last position, ms
static bool rep_paused;

static bool report(const char *what, const char *id, long at_ms, bool paused) {
	char path[64], body[400];
	snprintf(path, sizeof(path), "/Sessions/Playing%s", what);
	snprintf(body, sizeof(body),
			 "{\"ItemId\":\"%s\",\"PositionTicks\":%lld,\"IsPaused\":%s,\"CanSeek\":true,\"PlayMethod\":\"%s\"}", id,
			 (long long)at_ms * 10000, paused ? "true" : "false", jf_transcode_kbps() ? "Transcode" : "DirectStream");
	return send("POST", path, body);
}

static bool jf_timeline(const char *id, const char *state, long at_ms, long len_ms) {
	(void)len_ms;
	bool stop = strcmp(state, "stopped") == 0, paused = strcmp(state, "paused") == 0;
	bool same = strcmp(rep_started, id) == 0;
	bool ok = true;
	if (rep_started[0] && (!same || stop)) {
		ok = report("/Stopped", rep_started, stop && same ? at_ms : rep_pos, false);
		rep_started[0] = '\0';
	}
	if (stop) {
		return ok;
	}
	if (strcmp(rep_started, id) != 0) {
		ok = report("", id, at_ms, paused);
		snprintf(rep_started, sizeof(rep_started), "%s", id);
	} else {
		ok = report("/Progress", id, at_ms, paused);
	}
	rep_pos = at_ms;
	rep_paused = paused;
	return ok;
}

// A play made offline. With datePlayed the server adds one to the play count;
// without it, it only marks the track played (Muse+, plorpos-vgr.5).
static bool jf_scrobble(const char *id) {
	char uid[64], path[300], iso[32];
	user_id(uid, sizeof(uid));
	time_t now = time(NULL);
	struct tm tm;
	gmtime_r(&now, &tm);
	strftime(iso, sizeof(iso), "%Y-%m-%dT%H:%M:%S.000Z", &tm);
	snprintf(path, sizeof(path), "/UserPlayedItems/%s?userId=%s&datePlayed=%s", id, uid, iso);
	char *body = NULL;
	int status = 0;
	bool ok = request("POST", path, NULL, &body, &status);
	free(body);
	// A track the server no longer has is not worth keeping.
	return ok || status == 404;
}

// Jellyfin 12.4 holds the playing item's user data as it was at Playing and
// writes it back with every Progress and the Stopped, so a favourite changed
// mid-track was undone within seconds. Stopped first (at 0, so a track starred
// past 90% is not counted twice), the change, then a fresh Playing that reads
// the new flag (Muse+, plorpos-vgr.20). Same worker as the reports.
static bool jf_set_favourite(const char *id, bool album, bool on) {
	char uid[64], path[200];
	user_id(uid, sizeof(uid));
	bool playing = !album && strcmp(id, rep_started) == 0;
	if (playing) {
		report("/Stopped", id, 0, false);
	}
	snprintf(path, sizeof(path), "/UserFavoriteItems/%s?userId=%s", id, uid);
	bool ok = send(on ? "POST" : "DELETE", path, NULL);
	if (playing) {
		report("", id, rep_pos, rep_paused);
	}
	return ok;
}

static bool jf_get_favourite(const char *id, bool *on) {
	char uid[64], path[200];
	user_id(uid, sizeof(uid));
	snprintf(path, sizeof(path), "/Items/%s?userId=%s", id, uid);
	char *body;
	json_doc_t doc;
	if (!get_json(path, &body, &doc)) {
		return false;
	}
	int user_data = json_get(&doc, json_root(&doc), "UserData");
	bool known = user_data >= 0;
	*on = known && json_obj_bool(&doc, user_data, "IsFavorite", false);
	json_free(&doc);
	free(body);
	return known;
}

static bool jf_pl_create(const char *name, const char *track_id, char *id_out, size_t id_size) {
	char uid[64], nm[400], body[700];
	user_id(uid, sizeof(uid));
	json_escape(name, nm, sizeof(nm));
	snprintf(body, sizeof(body), "{\"Name\":\"%s\",\"UserId\":\"%s\",\"MediaType\":\"Audio\",\"Ids\":[\"%s\"]}", nm, uid,
			 track_id);
	char *answer = NULL;
	int status = 0;
	id_out[0] = '\0';
	if (request("POST", "/Playlists", body, &answer, &status) && answer) {
		json_doc_t doc;
		if (json_parse(answer, &doc)) {
			json_obj_str(&doc, json_root(&doc), "Id", id_out, id_size);
			json_free(&doc);
		}
	}
	free(answer);
	return id_out[0] != '\0';
}

static bool jf_pl_add(const char *playlist_id, const char *track_id) {
	char uid[64], path[300];
	user_id(uid, sizeof(uid));
	snprintf(path, sizeof(path), "/Playlists/%s/Items?ids=%s&userId=%s", playlist_id, track_id, uid);
	return send("POST", path, NULL);
}

// By the entry's PlaylistItemId, which is what an edit names: found by reading
// the playlist. The first entry of that track goes.
static bool jf_pl_remove(const char *playlist_id, const char *track_id) {
	char uid[64], path[300], entry[64] = "";
	user_id(uid, sizeof(uid));
	snprintf(path, sizeof(path), "/Playlists/%s/Items?userId=%s&EnableUserData=false&EnableImages=false", playlist_id,
			 uid);
	char *body;
	json_doc_t doc;
	if (!get_json(path, &body, &doc)) {
		return false;
	}
	int items = json_get(&doc, json_root(&doc), "Items");
	for (int i = 0; i < json_len(&doc, items) && !entry[0]; i++) {
		int it = json_at(&doc, items, i);
		char id[MSRV_ID_MAX] = "";
		json_obj_str(&doc, it, "Id", id, sizeof(id));
		if (strcmp(id, track_id) == 0) {
			json_obj_str(&doc, it, "PlaylistItemId", entry, sizeof(entry));
		}
	}
	json_free(&doc);
	free(body);
	if (!entry[0]) {
		return true; // not there (any more): nothing to do
	}
	snprintf(path, sizeof(path), "/Playlists/%s/Items?entryIds=%s", playlist_id, entry);
	return send("DELETE", path, NULL);
}

static bool jf_pl_rename(const char *playlist_id, const char *name) {
	char nm[400], body[500], path[120];
	json_escape(name, nm, sizeof(nm));
	snprintf(body, sizeof(body), "{\"Name\":\"%s\"}", nm);
	snprintf(path, sizeof(path), "/Playlists/%s", playlist_id);
	return send("POST", path, body);
}

static bool jf_pl_delete(const char *playlist_id) {
	char path[120];
	snprintf(path, sizeof(path), "/Items/%s", playlist_id);
	return send("DELETE", path, NULL);
}

// Jellyfin has no server-wide switch for downloads that the stream address
// minds: a file this account can play, it can keep.
static bool jf_downloads_allowed(void) { return true; }

const msrv_ops_t jellyfin_ops = {
	.tag = "jellyfin",
	.name_key = "jellyfin",
	.ready = jf_ready,
	.list = jf_list,
	.stream_url = jf_stream_url,
	.expected_ext = jf_expected_ext,
	.transcode_kbps = jf_transcode_kbps,
	.cover_url = jf_cover_url,
	.last_error = jf_last_error,
	.timeline = jf_timeline,
	.timeline_ms = 10000,
	.scrobble = jf_scrobble,
	.set_favourite = jf_set_favourite,
	.get_favourite = jf_get_favourite,
	.pl_create = jf_pl_create,
	.pl_add = jf_pl_add,
	.pl_remove = jf_pl_remove,
	.pl_rename = jf_pl_rename,
	.pl_delete = jf_pl_delete,
	.folder = "Jellyfin",
	.downloads_allowed = jf_downloads_allowed,
	.download_url = jf_download_url,
};
