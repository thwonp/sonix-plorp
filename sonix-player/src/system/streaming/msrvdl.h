#ifndef MSRVDL_H
#define MSRVDL_H

#include <stdbool.h>
#include <stddef.h>

#include "src/system/streaming/msrv.h"

// Downloads from the media servers into the card's music, as Muse+ keeps them:
//
//   <root>/Music/<Jellyfin|Plex>/<artist>/<album>/NN <title>.<ext>
//
// at the server's Download quality, with a "<file>.tags" sidecar (title,
// artist, album, album artist, track number -- what the library reads -- plus
// msrv_tag= and msrv_id=, which tell the player the file is that server item)
// and the album's cover.jpg beside them. Each server folder keeps an index of
// what it holds, .msrv-downloads.tsv ("<id>\t<path under the folder>"), which
// is how a tap in the server's lists plays the copy on the card instead of
// streaming it.
//
// One queue for every server, one download at a time, on its own thread. A
// queued thing is a track, an album or a playlist; an album or a playlist is
// read from the server a page at a time while it downloads.

#define MSRVDL_QUEUE_MAX 24

// Where the music folder is. NULL or "" stops what runs and queues nothing.
void msrvdl_set_root(const char *card_root);

// Queues a track, an album or a playlist of server `tag`. False when the queue
// is full, it is already queued, or there is no card.
bool msrvdl_enqueue(const char *tag, const msrv_item_t *item);

typedef struct {
	unsigned seq; // names the entry for msrvdl_cancel()
	char tag[16];
	msrv_item_kind_t kind;
	char title[160];
	bool running;
	int track;	 // 1-based, the one downloading
	int tracks;	 // how many, 0 while not known
	int percent; // of the track downloading
} msrvdl_entry_t;

// The queue, running entry first.
int msrvdl_list(msrvdl_entry_t *out, int max);
void msrvdl_cancel(unsigned seq);
bool msrvdl_busy(void);

// Called on the download thread when an entry ends: `error` is NULL when it
// went through, else a language key. `title` is the entry's.
void msrvdl_set_finished_cb(void (*cb)(const char *title, const char *error));

// For each of `count` ids of server `tag`, the downloaded copy's path, or ""
// when there is none. Reads the index once. Worker threads.
void msrvdl_find_local(const char *tag, const char *const *ids, int count, char (*paths)[512]);

#endif
