#ifndef PLAYCOUNT_H
#define PLAYCOUNT_H

#include <stdbool.h>

// ---------------------------------------------------------------------------
// Following what is played: the one place that decides when a play starts and
// when it has been listened to long enough to count.
//
// Once a second a timer looks at the player. A play counts by Last.fm's rule
// (playcount_play_counts): a track of at least 30 seconds, played for half its
// length or for four minutes. Only time actually playing counts -- not a pause,
// not the device asleep -- and a track started again, by repeat-one or by hand,
// is a new play. Stations, audiobooks and podcasts are never counted.
//
// What it works out goes to the player's own play counts (library_note_play,
// for the Most played list, kept only for tracks the library has indexed). The
// same tick tells Jellyfin and Plex what of theirs is playing (msrvsync_tick).
// ---------------------------------------------------------------------------

// Starts the once-a-second timer. GUI thread, after lv_init() and the audio.
void playcount_init(void);

// Last.fm's rule for a play that counts: a track of at least 30 seconds,
// listened to for half its length or for four minutes, whichever comes first.
// `listened` is time actually played, in seconds.
bool playcount_play_counts(double length, double listened);

#endif // PLAYCOUNT_H
