#ifndef MSRVSYNC_H
#define MSRVSYNC_H

#include <stdbool.h>
#include <stddef.h>

#include "src/system/streaming/msrv.h"

// What the media servers (Jellyfin, Plex) are told about this player's
// listening, and the favourites both ways -- Muse+'s rules (plorpOS msrv.c):
//
//   * reports while a server's track plays: Plex a timeline every 5 s,
//     Jellyfin Playing / Progress / Stopped (every 10 s), each on a change of
//     state too, and one the moment 90% is crossed, which is where both count
//     the play;
//   * never a "stopped" between two tracks of the same server, nor for a track
//     that has not played: on Plex it ends the user's transcode on the server,
//     the next track's included;
//   * no network at 90%: the play is kept (msrv_plays.tsv beside the
//     settings) and sent once the server answers (Jellyfin: played with a
//     date, Plex: a scrobble);
//   * the star on a server track is the server's favourite. A small mirror
//     of what is known keeps the star right without asking every time.
//
// Every request runs on one worker thread, one at a time, in order.

// The servers this player knows, by tag ("jellyfin", "plex").
const msrv_ops_t *msrvsync_ops(const char *tag);
int msrvsync_source_count(void);
const msrv_ops_t *msrvsync_source(int index);

// The server item a file on the card is: a track in the stream cache, or a
// download (whose ".tags" sidecar names it). False for anything else.
bool msrvsync_track_of(const char *path, char *tag, size_t tag_size, char *id, size_t id_size);

// Once a second, from the interface thread, with what audio.c says: the file,
// AUDIO_STATUS_*, the position and the length in seconds.
void msrvsync_tick(const char *file, int status, double at, double len);

// What lists said about favourites (any thread).
void msrvsync_note_items(const char *tag, const msrv_item_t *items, int count);

// Whether the server has this item as a favourite, as far as is known.
// `known` (may be NULL) says whether it is known at all.
bool msrvsync_is_favourite(const char *tag, const char *id, bool *known);

// Sets or clears the favourite. The mirror changes at once; `done` is called
// on the worker with the result (the mirror is put back on failure).
void msrvsync_favourite_set(const char *tag, const char *id, bool album, bool on, void (*done)(bool ok, void *user),
							void *user);

// Called on the worker when what is known about a favourite changed by itself
// (a lookup for the track that started). The player redraws its star.
void msrvsync_set_changed_cb(void (*cb)(void));

// A request under way or waiting: keeps Wi-Fi up (power.c).
bool msrvsync_network_wanted(void);

#endif
