#ifndef PODCASTLISTS_H
#define PODCASTLISTS_H

#include <stdbool.h>
#include <stddef.h>

#include "src/system/streaming/podcast.h"

// Three lists of episodes across every podcast, kept in podcast.db (table
// PODCAST_LISTS) beside the followed podcasts and the episodes' states:
//
//   * Up Next: the podcast queue. The episode playing is its first; when an
//     episode ends it leaves the list and the next one starts, and an empty
//     list means playback stops there (podcastpage.c does the playing);
//   * Favourites: starred episodes, newest starred first. A favourite's
//     download is never deleted by itself (podcastlists_is_favourite());
//   * New: the newest episodes not yet heard of the followed podcasts, at most
//     PODCASTLIST_MAX, rebuilt from their feeds in the background
//     (podcastpage.c) and kept here so it shows at once, with or without a
//     network.
//
// Each entry carries the whole catalogue record, so it can be listed and
// started -- streamed, or played from the card -- without reading its feed
// again. A file copied into the Podcast folder by hand has episode id 0 and is
// known by its path alone.
//
// The lists live in memory and are written through at every change: they are
// short, and a change is a tap. Every call is thread-safe.

typedef enum {
	PODCASTLIST_UPNEXT = 0,
	PODCASTLIST_FAVOURITES = 1,
	PODCASTLIST_NEW = 2,
	PODCASTLIST_COUNT
} podcastlist_t;

// The most each list holds. An OPML import of fifty podcasts must not flood
// New, and a queue or a list of favourites this long is already more than
// anybody scrolls.
#define PODCASTLIST_MAX 100

typedef struct {
	podcast_episode_t episode; // id 0 for a file copied by hand
	char path[512];			   // its file on the card, absolute; "" when it has none
} podcastlist_entry_t;

// Where the card is; loads the lists. NULL or empty forgets them. Once at
// startup and on every card change, like podcaststate_set_root().
void podcastlists_set_root(const char *sd_root);

// Reads the lists again when podcast.db was deleted or replaced underneath.
void podcastlists_reload_if_replaced(void);

// A number that changes at every change to any list: a page showing them draws
// again when it moves.
unsigned podcastlists_revision(void);

int podcastlists_count(podcastlist_t list);

// A copy of entry `index`. False past the end.
bool podcastlists_get(podcastlist_t list, int index, podcastlist_entry_t *out);

// Copies of the whole list, up to `max`. Returns how many.
int podcastlists_snapshot(podcastlist_t list, podcastlist_entry_t *out, int max);

// Where the episode -- by its catalogue id, or by its file -- stands in the
// list, or -1. Either may be 0 / NULL.
int podcastlists_find(podcastlist_t list, long long episode_id, const char *path);

// Puts `entry` at `at` (0 is the top; past the end, or -1, appends). An entry
// already in the list moves there instead. When the list is full the last
// entry makes room. False when it cannot be stored.
bool podcastlists_put(podcastlist_t list, const podcastlist_entry_t *entry, int at);

// Takes entry `index` out.
void podcastlists_remove(podcastlist_t list, int index);

// Moves entry `from` to `to`, the others keeping their order.
void podcastlists_move(podcastlist_t list, int from, int to);

// The whole of New at once, newest first: a rebuild from the feeds.
void podcastlists_replace(podcastlist_t list, const podcastlist_entry_t *entries, int count);

// An episode of the catalogue has just been saved in the Podcast folder: its
// entries point at that file from now on.
void podcastlists_downloaded(long long episode_id, const char *path);

// Its file has been deleted from the card. An episode of the catalogue keeps
// its entries, which stream it from now on; a file copied by hand is gone, and
// its entries with it.
void podcastlists_forget(const char *path);

// Whether the episode is a favourite: what auto-delete asks before it deletes
// a download.
bool podcastlists_is_favourite(long long episode_id, const char *path);

#endif /* PODCASTLISTS_H */
