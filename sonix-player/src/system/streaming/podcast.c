#include "podcast.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "src/system/core/config.h"
#include "src/system/core/json.h"
#include "src/system/core/lang.h"
#include "src/system/net/http.h"
#include "src/system/streaming/podcastrss.h"
#include "src/system/streaming/podcastsubs.h"

// Finding podcasts: Apple's directory. Listening to them: their own feeds.
//
// Upstream Sonix asks Podcast Index for everything -- search, the chart, and
// every podcast's episodes -- which needs an application key and secret built
// into the firmware. Sonix Plorp has none, and needs none: Apple's search and
// chart are open, and both give each podcast's feed address. From there
// podcastrss.c reads the feed itself, which is also what makes the episode
// list as fresh as the publisher's.
//
// Search: https://itunes.apple.com/search (term, country).
// Chart:  https://itunes.apple.com/<country>/rss/toppodcasts/limit=N/json,
//         which names podcasts by Apple id only, so a lookup by ids follows
//         for the feed addresses.

#define APPLE_SEARCH "https://itunes.apple.com/search"
#define APPLE_LOOKUP "https://itunes.apple.com/lookup"
#define APPLE_CHART "https://itunes.apple.com/%s/rss/toppodcasts/limit=%d/json"

// Apple allows up to 200 results per search; the chart goes to 200 too.
#define APPLE_MAX 200
#define APPLE_BODY_MAX (2 * 1024 * 1024)
#define APPLE_TIMEOUT_SECS 15

static __thread char last_error[256];

const char *podcast_last_error(void) { return last_error; }

static void set_error(const char *what) { snprintf(last_error, sizeof(last_error), "%s", what ? what : ""); }

void podcast_set_last_error(const char *what) { set_error(what); }

// Nothing to configure any more: no keys.
bool podcast_configured(void) { return true; }

static __thread int last_raw_count;

int podcast_last_raw_count(void) { return last_raw_count; }

// Apple's catalogue and chart are per country, not per language. The country
// follows the interface language unless set in the settings file
// ([podcast] country = gb).
static const char *country_code(void) {
	const char *set = config_get("podcast", "country", "");
	if (set && set[0]) {
		return set;
	}
	static const struct {
		const char *name;
		const char *code;
	} MAP[] = {
		{"Italiano", "it"},
		{"English", "us"},
		{"Deutsch", "de"},
		{"Fran\xC3\xA7\x61is", "fr"},
		{"Espa\xC3\xB1ol", "es"},
		{"Japanese", "jp"},
		{"Nederlands", "nl"},
		{"Norsk", "no"},
		{"Polski", "pl"},
		{"Russian", "ru"},
		{"Ukrainian", "ua"},
		{"Chinese", "cn"},
		{"Portugu\xC3\xAAs BR", "br"},
		{"\xC4\x8C"
		 "e\xC5\xA1tina",
		 "cz"},
	};
	const char *current = lang_current();
	for (size_t i = 0; i < sizeof(MAP) / sizeof(MAP[0]); i++) {
		if (current && strcmp(current, MAP[i].name) == 0) {
			return MAP[i].code;
		}
	}
	return "us";
}

static char *apple_get(const char *url) {
	char *body = NULL;
	size_t len = 0;
	int status = 0;
	if (!http_get_ex(url, "User-Agent: " HTTP_USER_AGENT "\r\n", false, &body, &len, APPLE_BODY_MAX,
					 APPLE_TIMEOUT_SECS, &status) ||
		!body) {
		const char *why = http_last_error();
		set_error(why ? why : tr("podcast_i_cannot_reach_the_podcast_directory"));
		free(body);
		return NULL;
	}
	return body;
}

// A podcast as Apple describes it, made into one read from its feed: the id
// is the feed reader's, so following it, its episodes and everything kept
// about them work the same whichever way the podcast was found.
static bool take_feed(const char *feed_url, const char *title, const char *author, const char *image, int episodes,
					  podcast_feed_t *out) {
	if (!feed_url || !feed_url[0]) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	out->id = podcastrss_feed_id(feed_url);
	if (out->id <= 0) {
		return false;
	}
	podcastrss_remember(out->id, feed_url);
	snprintf(out->url, sizeof(out->url), "%s", feed_url);
	snprintf(out->title, sizeof(out->title), "%s", title ? title : "");
	snprintf(out->author, sizeof(out->author), "%s", author ? author : "");
	snprintf(out->image, sizeof(out->image), "%s", image ? image : "");
	out->episode_count = episodes;
	return true;
}

// Fills `out` from a search or lookup answer ("results": [...]). Results
// without a feed address (Apple lists a few) are skipped.
static int read_results(const char *body, podcast_feed_t *out, int max) {
	json_doc_t doc;
	if (!json_parse(body, &doc)) {
		set_error(tr("podcast_directory_unparsable"));
		return -1;
	}
	int results = json_get(&doc, json_root(&doc), "results");
	int n = 0, total = json_len(&doc, results);
	for (int i = 0; i < total && n < max; i++) {
		int r = json_at(&doc, results, i);
		char feed[PODCAST_FEED_URL_MAX] = "", title[PODCAST_TITLE_MAX] = "", author[PODCAST_AUTHOR_MAX] = "";
		char image[PODCAST_URL_MAX] = "";
		json_obj_str(&doc, r, "feedUrl", feed, sizeof(feed));
		json_obj_str(&doc, r, "collectionName", title, sizeof(title));
		json_obj_str(&doc, r, "artistName", author, sizeof(author));
		if (!json_obj_str(&doc, r, "artworkUrl600", image, sizeof(image)) || !image[0]) {
			json_obj_str(&doc, r, "artworkUrl100", image, sizeof(image));
		}
		int episodes = (int)json_obj_long(&doc, r, "trackCount", 0);
		if (take_feed(feed, title, author, image, episodes, &out[n])) {
			n++;
		}
	}
	last_raw_count = total;
	json_free(&doc);
	return n;
}

// ---------------------------------------------------------------------------
// the calls
// ---------------------------------------------------------------------------

// Whether a query is the address of a feed rather than words to search for.
static bool looks_like_address(const char *query) {
	return strncasecmp(query, "http://", 7) == 0 || strncasecmp(query, "https://", 8) == 0;
}

int podcast_search(const char *query, podcast_feed_t *out, int max) {
	if (!query || !query[0] || !out || max <= 0) {
		return -1;
	}
	if (looks_like_address(query)) {
		last_raw_count = 1;
		if (!podcastrss_read_feed(query, out)) {
			return -1;
		}
		podcastsubs_keep_address(out->id, query);
		return 1;
	}
	char encoded[512], url[800];
	http_url_encode(query, encoded, sizeof(encoded));
	snprintf(url, sizeof(url), APPLE_SEARCH "?media=podcast&entity=podcast&term=%s&country=%s&limit=%d", encoded,
			 country_code(), max > APPLE_MAX ? APPLE_MAX : max);
	char *body = apple_get(url);
	if (!body) {
		return -1;
	}
	int n = read_results(body, out, max);
	free(body);
	return n;
}

int podcast_trending(podcast_feed_t *out, int max) {
	if (!out || max <= 0) {
		return -1;
	}
	if (max > APPLE_MAX) {
		max = APPLE_MAX;
	}
	char url[200];
	snprintf(url, sizeof(url), APPLE_CHART, country_code(), max);
	char *body = apple_get(url);
	if (!body) {
		return -1;
	}

	// The chart: feed.entry[] with id.attributes."im:id". A chart of one
	// entry is an object rather than an array.
	json_doc_t doc;
	if (!json_parse(body, &doc)) {
		free(body);
		set_error(tr("podcast_directory_unparsable"));
		return -1;
	}
	int entries = json_path(&doc, json_root(&doc), "feed.entry");
	int count = entries < 0 ? 0 : doc.toks[entries].type == JSON_ARRAY ? json_len(&doc, entries) : 1;
	// Ids are digits only, up to ten each: the lookup takes them comma-joined.
	size_t ids_size = (size_t)count * 12 + 1;
	char *ids = malloc(ids_size);
	if (!ids) {
		json_free(&doc);
		free(body);
		return -1;
	}
	ids[0] = '\0';
	size_t used = 0;
	for (int i = 0; i < count; i++) {
		int e = doc.toks[entries].type == JSON_ARRAY ? json_at(&doc, entries, i) : entries;
		char id[24] = "";
		json_str(&doc, json_path(&doc, e, "id.attributes.im:id"), id, sizeof(id));
		if (!id[0] || strspn(id, "0123456789") != strlen(id)) {
			continue;
		}
		used += (size_t)snprintf(ids + used, ids_size - used, "%s%s", used ? "," : "", id);
	}
	json_free(&doc);
	free(body);

	if (!ids[0]) {
		free(ids);
		last_raw_count = 0;
		return 0;
	}
	size_t url2_size = strlen(ids) + 128;
	char *url2 = malloc(url2_size);
	if (!url2) {
		free(ids);
		return -1;
	}
	snprintf(url2, url2_size, APPLE_LOOKUP "?entity=podcast&country=%s&id=%s", country_code(), ids);
	free(ids);
	body = apple_get(url2);
	free(url2);
	if (!body) {
		return -1;
	}
	// The lookup answers in the order the ids were asked for: the chart's.
	int n = read_results(body, out, max);
	free(body);
	return n;
}

// A podcast read from its feed is found by its address, which the reader
// holds only for the feeds met since startup: the others are asked of the
// database it was kept in.
static void rss_find(long long feed_id) {
	char url[PODCAST_FEED_URL_MAX];
	if (!podcastrss_url_for(feed_id, url, sizeof(url)) && podcastsubs_address(feed_id, url, sizeof(url))) {
		podcastrss_remember(feed_id, url);
	}
}

// Every podcast is read from its feed now. An id from the old catalogue
// (followed under upstream Sonix) has no feed to read here.
int podcast_episodes(long long feed_id, podcast_episode_t *out, int max) {
	if (feed_id <= 0 || !out || max <= 0) {
		return -1;
	}
	if (!podcastrss_is_id(feed_id)) {
		set_error(tr("podcast_gone"));
		return -1;
	}
	rss_find(feed_id);
	return podcastrss_episodes(feed_id, out, max, &last_raw_count);
}

int podcast_newest_episodes(long long feed_id, podcast_episode_t *out, int max, podcast_feed_t *feed_out) {
	if (feed_id <= 0 || !out || max <= 0 || !podcastrss_is_id(feed_id)) {
		set_error(tr("podcast_gone"));
		return -1;
	}
	rss_find(feed_id);
	return podcastrss_episodes_uncached(feed_id, out, max, feed_out);
}

bool podcast_feed(long long feed_id, podcast_feed_t *out) {
	if (feed_id <= 0 || !out || !podcastrss_is_id(feed_id)) {
		set_error(tr("podcast_gone"));
		return false;
	}
	rss_find(feed_id);
	return podcastrss_feed(feed_id, out);
}

// An OPML import: the feed is read itself. 1 found, 0 not a podcast feed,
// -1 unreachable -- the same answers the catalogue lookup used to give.
int podcast_feed_by_url(const char *url, podcast_feed_t *out) {
	if (!url || !url[0] || !out) {
		return -1;
	}
	if (!podcastrss_read_feed(url, out)) {
		return 0;
	}
	if (!out->url[0]) {
		snprintf(out->url, sizeof(out->url), "%s", url);
	}
	podcastsubs_keep_address(out->id, url);
	return 1;
}

// An episode alone, without its feed: only a feed knows its episodes.
bool podcast_episode(long long episode_id, podcast_episode_t *out) {
	(void)episode_id;
	(void)out;
	set_error(tr("podcast_episode_gone"));
	return false;
}

bool podcast_episode_in_feed(long long feed_id, long long episode_id, podcast_episode_t *out) {
	if (!podcastrss_is_id(episode_id)) {
		set_error(tr("podcast_episode_gone"));
		return false;
	}
	rss_find(feed_id);
	return podcastrss_episode(feed_id, episode_id, out);
}

// ---------------------------------------------------------------------------
// the two skip intervals
// ---------------------------------------------------------------------------

// Only the three values the buttons can draw: a hand-edited config file must
// not be able to give the player a seven-hundred-second skip behind an icon
// that says ten.
static int clamp_skip(int value) {
	if (value == PODCAST_SKIP_LONG) {
		return PODCAST_SKIP_LONG;
	}
	if (value == PODCAST_SKIP_HUGE) {
		return PODCAST_SKIP_HUGE;
	}
	return PODCAST_SKIP_SHORT;
}

// The defaults are not the audiobook ones (-10/+10): on a podcast the forward
// skip is almost always used to jump a sponsor read, and thirty seconds is that
// length.
int podcast_skip_back(void) { return clamp_skip(config_get_int("podcast", "skip_back", PODCAST_SKIP_SHORT)); }

int podcast_skip_forward(void) { return clamp_skip(config_get_int("podcast", "skip_forward", PODCAST_SKIP_LONG)); }

void podcast_set_skip_back(int seconds) { config_set_int("podcast", "skip_back", clamp_skip(seconds)); }

void podcast_set_skip_forward(int seconds) { config_set_int("podcast", "skip_forward", clamp_skip(seconds)); }

int podcast_speed_permille(void) {
	long value = config_get_int("podcast", "speed", 1000);
	if (value < 250 || value > 4000) {
		value = 1000;
	}
	return (int)value;
}

void podcast_set_speed_permille(int permille) {
	if (permille < 250 || permille > 4000) {
		permille = 1000;
	}
	config_set_int("podcast", "speed", permille);
}

double podcast_speed(void) { return (double)podcast_speed_permille() / 1000.0; }

bool podcast_stop_at_episode_end(void) { return config_get_int("podcast", "stop_episode_end", 0) != 0; }

void podcast_set_stop_at_episode_end(bool on) { config_set_int("podcast", "stop_episode_end", on ? 1 : 0); }

bool podcast_offline_mode(void) { return config_get_int("podcast", "offline_mode", 0) != 0; }

void podcast_set_offline_mode(bool on) {
	config_set_int("podcast", "offline_mode", on ? 1 : 0);
	config_save();
}

podcast_autodelete_t podcast_autodelete(void) {
	long value = config_get_int("podcast", "auto_delete", PODCAST_AUTODELETE_OFF);
	return value == PODCAST_AUTODELETE_PLAYED || value == PODCAST_AUTODELETE_DAY ? (podcast_autodelete_t)value
																				   : PODCAST_AUTODELETE_OFF;
}

void podcast_set_autodelete(podcast_autodelete_t mode) {
	config_set_int("podcast", "auto_delete", (int)mode);
	config_save();
}

bool podcast_auto_rewind(void) { return config_get_int("podcast", "auto_rewind", 1) != 0; }

void podcast_set_auto_rewind(bool on) {
	config_set_int("podcast", "auto_rewind", on ? 1 : 0);
	config_save();
}

// The Audiobookshelf app's steps, as Muse+ has them: nothing under ten
// seconds, then further the longer the pause.
double podcast_rewind_for(double paused_secs) {
	if (paused_secs < 10) {
		return 0;
	}
	if (paused_secs < 60) {
		return 3;
	}
	if (paused_secs < 300) {
		return 10;
	}
	if (paused_secs < 1800) {
		return 20;
	}
	return 30;
}
