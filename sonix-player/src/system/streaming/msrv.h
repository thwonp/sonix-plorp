#ifndef MSRV_H
#define MSRV_H

#include <stdbool.h>
#include <stddef.h>

// Media servers: the owner's own music on a Jellyfin or Plex server, browsed
// and played from the Streaming section.
//
// The server is browsed live, page by page, the way Tidal and Qobuz are:
// every list is one request for the view the server already knows how to
// build (artists, albums, playlists, favourites, most played, search). A local
// index of the whole library -- what plorpOS's Muse+ keeps -- would not fit:
// the R1 has under 30 MB to spare, and a library of tens of thousands of
// tracks does not. A track is played the way a Qobuz one is: downloaded into
// msrvcache on the card and played as a file while it arrives.
//
// What is shared lives here and in msrvcache/msrvpage; each server supplies an
// msrv_ops_t (jellyfin.c, plex.c).

#define MSRV_ID_MAX 64

typedef enum {
	MSRV_ITEM_TRACK,
	MSRV_ITEM_ALBUM,
	MSRV_ITEM_ARTIST,
	MSRV_ITEM_PLAYLIST,
} msrv_item_kind_t;

// One row of a list. Only what a row and the player need.
typedef struct {
	msrv_item_kind_t kind;
	char id[MSRV_ID_MAX];
	char title[160];
	char artist[128];		// tracks and albums
	char album[160];		// tracks
	char album_id[MSRV_ID_MAX]; // tracks
	char cover[96];			// the backend's own image reference; see cover_url
	char ext[8];			// tracks: the original file's container ("flac", "mp3", ...)
	char media[128];		// tracks: the backend's own reference to the audio (Plex: the Part key)
	int number;				// tracks: the track number; playlists: how many tracks
	int year;				// albums
	int duration;			// tracks: seconds
	bool favourite;			// tracks and albums: a favourite of the user's (Plex: loved)
	bool smart;				// playlists: built by the server from rules, so not editable
} msrv_item_t;

typedef enum {
	MSRV_L_ARTISTS,			// all album artists
	MSRV_L_ALBUMS,			// all albums, by name
	MSRV_L_RECENT,			// albums, newest first
	MSRV_L_ARTIST_ALBUMS,	// arg = artist id
	MSRV_L_ALBUM_TRACKS,	// arg = album id
	MSRV_L_PLAYLISTS,		// the user's audio playlists
	MSRV_L_PLAYLIST_TRACKS, // arg = playlist id
	MSRV_L_FAV_TRACKS,		// favourite tracks
	MSRV_L_FAV_ALBUMS,		// favourite albums
	MSRV_L_MOST_PLAYED,		// tracks, most played first
	MSRV_L_SEARCH_TRACKS,	// arg = query
	MSRV_L_SEARCH_ALBUMS,	// arg = query
	MSRV_L_SEARCH_ARTISTS,	// arg = query
} msrv_list_t;

typedef struct {
	// "jellyfin", "plex": the cache folder, the config section, the log prefix.
	const char *tag;
	// Language key of the source's name ("jellyfin", "plex").
	const char *name_key;

	// Signed in and a library chosen: the lists can be asked for.
	bool (*ready)(void);

	// One page of a list: up to `limit` items from `offset` into `out`.
	// `*count` gets how many came back, `*more` whether the server has more
	// after them. Worker thread. False on failure, with last_error() set.
	bool (*list)(msrv_list_t kind, const char *arg, int offset, int limit, msrv_item_t *out, int *count,
				 bool *more);

	// Where to download a track from, at the quality chosen in the settings,
	// and the extension the file gets ("mp3" for a transcode). Worker thread.
	bool (*stream_url)(const msrv_item_t *track, char *url, size_t url_size, char *ext, size_t ext_size);

	// The extension stream_url() will give this track, without asking the
	// server: the queue needs the file's final name before the download starts.
	void (*expected_ext)(const msrv_item_t *track, char *ext, size_t ext_size);

	// The MP3 bitrate tracks are converted to now, in kbps; 0 for originals.
	int (*transcode_kbps)(void);

	// A picture's address for an item's `cover`, `px` square. The address
	// carries its own credentials. False when the item has none.
	bool (*cover_url)(const char *cover, int px, char *url, size_t url_size);

	// Why the last call failed, as a language key, or NULL.
	const char *(*last_error)(void);

	// --- what plays (msrvsync.c, its worker thread only) ---------------------

	// The player's state for a track: "playing", "paused" or "stopped", at
	// `at_ms` of `len_ms`. The backend turns it into its own reports (Plex: a
	// timeline; Jellyfin: Playing, then Progress, then Stopped). False when
	// the server did not take it.
	bool (*timeline)(const char *id, const char *state, long at_ms, long len_ms);
	// How often a "playing" report is repeated while nothing changes, in ms.
	int timeline_ms;
	// A play made with no server to tell, sent when there is one. True when
	// the server took it (or it is not one the server can take: dropped).
	bool (*scrobble)(const char *id);

	// --- the user's own data (worker threads) --------------------------------

	// Marks a track or an album a favourite, or not.
	bool (*set_favourite)(const char *id, bool album, bool on);
	// Asks whether a track is a favourite. False when the server did not say.
	bool (*get_favourite)(const char *id, bool *on);

	// Playlists. Smart ones are never offered for editing.
	bool (*pl_create)(const char *name, const char *track_id, char *id_out, size_t id_size);
	bool (*pl_add)(const char *playlist_id, const char *track_id);
	bool (*pl_remove)(const char *playlist_id, const char *track_id);
	bool (*pl_rename)(const char *playlist_id, const char *name);
	bool (*pl_delete)(const char *playlist_id);

	// --- downloads to the card (msrvdl.c) ------------------------------------

	// The folder under Music/ downloads go to ("Jellyfin", "Plex").
	const char *folder;
	// Whether the server lets this account download. Worker thread.
	bool (*downloads_allowed)(void);
	// Like stream_url, at the download quality.
	bool (*download_url)(const msrv_item_t *track, char *url, size_t url_size, char *ext, size_t ext_size);
} msrv_ops_t;

#endif
