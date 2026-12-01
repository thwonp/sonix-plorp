#ifndef MSRVCACHE_H
#define MSRVCACHE_H

#include <stdbool.h>
#include <stddef.h>

#include "src/system/streaming/streamturn.h"

// Tracks from media servers (Jellyfin, Plex) downloaded to the card and then
// played like any other file.
//
// A generalised copy of qobuzcache: same reasoning, same machinery. Why
// download instead of decoding as it arrives:
//
//   * decoder_open() wants a path, and behind it are several decoders (FLAC,
//     ALAC, Opus, WavPack...) that open the file themselves. Making them read
//     from a socket would mean an abstraction layer inside each one;
//   * seeking inside a track requires going backwards, and a socket cannot;
//   * with the file on disk, the queue, the equalizer, ReplayGain, chapters and
//     the progress bar all work with no extra code.
//
// Several servers share this one cache. Every track is named by two strings:
// a `tag` saying which kind of server it came from ("jellyfin", "plex") and
// the server's own item `id` (Jellyfin: 32 hex chars, Plex: a numeric
// ratingKey). Both are opaque here, and both are checked: only
// [A-Za-z0-9_-], at most 63 chars. Anything else is refused, because the id
// becomes a file name and a "../" in it would write somewhere else entirely.
//
// Layout on the card:
//
//   <sd_root>/.local/msrv-cache/<tag>/<id>.<ext>             the track
//   <sd_root>/.local/msrv-cache/<tag>/<id>.<ext>.tags        title, artist...
//   <sd_root>/.local/msrv-cache/<tag>/<id>.jpg               the cover
//   <sd_root>/.local/msrv-cache/<tag>/<id>.<ext>.incompleto  "not finished"
//
// The track is not always waited for. For FLAC and MP3 playback starts while
// the file is still downloading: as soon as there is enough for the decoder,
// playback begins and the rest arrives underneath -- the reader that knows how
// to wait is in decode/growfile.c, and only the FLAC and MP3 decoders use it.
// Every other format (m4a, ogg, opus, wav...) must be complete on the card
// before the decoder opens it, so for those msrvcache_start() returns only
// once the download has finished.

#define MSRVCACHE_DIR ".local/msrv-cache"

// How large the cache may grow before the oldest tracks are dropped. One cap
// for the whole cache, every server together: the card does not care which
// server a file came from. One GB is about thirty 16/44 albums.
#define MSRVCACHE_MAX_BYTES (1024L * 1024L * 1024L)

// Longest tag or id accepted, without the terminator.
#define MSRVCACHE_ID_MAX 63

// Where the card is. Called once at startup and on every card change; NULL or
// empty disables the cache (and with it media-server playback, which cannot
// play anything without it).
void msrvcache_set_root(const char *sd_root);
bool msrvcache_ready(void);

// The path this track would have, for the extension `ext` ("flac", "mp3",
// "m4a", "ogg", "opus", "wav"...; a leading dot and upper case are accepted).
// Says nothing about whether it exists. Empty when the cache is not ready or
// the tag, id or extension is not acceptable.
void msrvcache_path(const char *tag, const char *id, const char *ext, char *out, size_t size);

// True if the track has been downloaded in full under that extension.
bool msrvcache_has(const char *tag, const char *id, const char *ext, char *out, size_t size);

// Like msrvcache_has, but without knowing the extension: finds a complete file
// for this id whatever its extension. Needed by callers that queue a track
// before asking the server for it -- if the server sent a different container
// the file is still found.
bool msrvcache_find(const char *tag, const char *id, char *out, size_t size);

// Starts downloading `url` into the cache and puts the local path in `out`.
//
// `url` is http:// or https:// and self-contained (any token in the query
// string); no extra headers are sent. `ext` is the extension the file is saved
// under, which is how the decoder picks its path: nothing opens a FLAC named
// .bin.
//
// For "flac" and "mp3": returns as soon as there is enough material for the
// decoder to open the file (STREAM_PREBUFFER bytes, or all of it if the track
// is shorter, more on a slow network -- see streamturn.h); the rest keeps
// downloading on its own thread. The caller can hand the path to playback
// immediately. Blocks for the duration of the prebuffer.
//
// For any other extension: does NOT return until the whole file is on the card
// (true) or the download has failed or been abandoned (false). This can take a
// long time on a slow network; the slow-start callback is told the estimate.
//
// Either way it blocks, so it must be called from a worker thread, never from
// the GUI thread.
//
// A track already in the cache returns immediately without touching the
// network. `duration_secs` is the track duration according to the server: it
// gives the bytes per second playback will consume, and hence how much must be
// in hand before starting. 0 when unknown (a fixed prebuffer is used).
// `expected_bytes`: the size the file should reach, when the caller can tell
// (a constant-bitrate transcode: duration x bitrate). Used only when the server
// sends no length -- Jellyfin streams transcodes chunked -- so the decoder can
// still work out the track's length and the position. 0 when unknown.
bool msrvcache_start(const char *tag, const char *id, const char *url, const char *ext, int duration_secs,
					 long expected_bytes, char *out, size_t size);

// Waits until no download is in progress. Only one runs at a time: a caller
// prefetching the next track calls this before starting, otherwise it competes
// for network and card with the track being listened to right now.
void msrvcache_wait_idle(void);

// Called when the start will take more than a moment, with the estimate in
// seconds: a prebuffer on a network slower than the track, or a whole file that
// must arrive before a non-growable format can play.
//
// Called from the download thread: the receiver must bounce to the GUI thread
// itself.
void msrvcache_set_slow_start_cb(void (*cb)(int seconds));

// The prebuffer -- how long to wait before starting the decoder, and how it is
// worked out -- is identical for every service and lives in streamturn.h, so
// that the numbers cannot drift apart.

// Abandons downloads in progress. Call when switching to another track: the
// previous one is no longer needed and the bandwidth belongs to this one.
// Registered with streamturn, so streamturn_abandon_all() reaches it too.
void msrvcache_abandon_all(void);

// The track downloading right now: true with its tag and id copied out, false
// (and empty strings) when idle. This is the robust way to ask "is this track
// already downloading?": by id, not by path.
bool msrvcache_downloading(char *tag, size_t tag_size, char *id, size_t id_size);

// "A media server needs the network", even when nothing is downloading at this
// instant. For the Wi-Fi parking logic (power.c): between "the track ended and
// the next one is not there" and "the next one's bytes started arriving" sit
// the playback stop and a request for the file, and in that gap nothing plays
// and nothing is downloading, so without this flag parking would take Wi-Fi
// down under the download about to start.
void msrvcache_set_network_wanted(bool wanted);
bool msrvcache_network_wanted(void);

// True if `path` is inside the cache (any server). Needed by the details page,
// which must not show a cache file path, and by the library, which must not
// index it.
bool msrvcache_owns(const char *path);

// The cache root (".../.local/msrv-cache"), or NULL with no card. For callers
// that must ignore it or clean up whatever pointed into it.
const char *msrvcache_dir(void);

// Writes beside the track what the server knows and the file may not: title,
// artist, album (in `<file>.tags`) and the cover (in `<id>.jpg`).
//
// A sidecar rather than rewriting the tags inside the file because it is
// reversible, does not touch the audio, and is read unaided by both metadata.c
// and the cover loader (which already finds an image named after the track).
// `cover_url`, when given, is fetched as is: like the track URL it must carry
// its own token.
void msrvcache_write_sidecars(const char *tag, const char *id, const char *ext, const char *title, const char *artist,
							  const char *album, const char *album_id, int track_number, const char *cover_url);

// The server's album id the track belongs to, read back from the sidecar. False
// if the path is not from this cache or the sidecar does not say. Used by
// "Show album" in the player.
bool msrvcache_album_id(const char *path, char *out, size_t size);

// Why the last msrvcache_start() failed, as a sentence fit to display. Empty
// on success. Per thread, like http_last_error().
const char *msrvcache_last_error(void);

// The tag and id from the local path. The directory is the tag and the file
// name is the id ("<root>/jellyfin/<id>.flac"), so no table is needed: a
// playing file always maps back to its server item, which is what lets the
// player's favourite star and playlists reach the account instead of the local
// database. False (and empty strings) when the path is not from this cache.
bool msrvcache_track_of(const char *path, char *tag, size_t tag_size, char *id, size_t id_size);

// How many tracks between automatic cache sweeps. Ten is about three quarters
// of an hour of listening: enough not to re-download constantly, small enough
// not to leave half the card occupied by transient files.
#define MSRVCACHE_CLEAR_EVERY 10

// Call for every track that enters the cache, with its path. Sweeps every
// MSRVCACHE_CLEAR_EVERY calls.
//
// The path serves two purposes: counting, and keeping a ring of recently
// downloaded files. Those are never dropped, because an instant passes between
// the download and the track appearing in the queue, and in that instant a
// sweep would have deleted them, stopping playback at the following track.
void msrvcache_note_played(const char *path);

// How many paths can be protected from the automatic sweep.
#define MSRVCACHE_PROTECTED_MAX 64

// The tracks the queue expects to play: the current one and those after it. The
// automatic sweep skips them, otherwise it would delete tracks already queued
// and playback would stop mid-album with the next file gone.
//
// Call from the GUI thread, the only owner of the queue.
void msrvcache_set_protected(const char *const *paths, int count);

// Call on the way out (shutdown, reboot): the cache does not survive a power
// cycle.
void msrvcache_clear_on_exit(void);

// Current size (every server together), and how to empty it.
long msrvcache_bytes(void);
void msrvcache_clear(void);

#endif /* MSRVCACHE_H */
