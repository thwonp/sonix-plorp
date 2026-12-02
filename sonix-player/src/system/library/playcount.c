#include "playcount.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "lvgl/lvgl.h"

#include "src/system/audio/audio.h"
#include "src/system/library/library.h"
#include "src/system/playback/audiobook.h"
#include "src/system/streaming/msrvsync.h"
#include "src/system/streaming/podcastcache.h"
#include "src/system/streaming/radio.h"

#define TICK_MS 1000

// A longer step between two ticks than this is the device having been asleep,
// not listening.
#define STEP_MAX_SECS 5.0

// Back at the start of the same file, after being this far into it: played
// again.
#define AGAIN_NEAR_START_SECS 5.0
#define AGAIN_BACK_SECS 10.0

// Last.fm's rule: a track of at least 30 seconds, listened to for half its
// length or for four minutes.
#define COUNT_MIN_LENGTH 30.0
#define COUNT_ENOUGH 240.0

// GUI thread only. `file` is "" while no play is under way.
static struct {
	char file[512];
	bool skip;
	bool counted; // already added to the library's play count
	bool was_playing;
	double listened;
	double last_tick;
	double last_position;
	double duration;
} play;

static double boot_seconds(void) {
	struct timespec ts;
#ifdef CLOCK_BOOTTIME
	if (clock_gettime(CLOCK_BOOTTIME, &ts) != 0)
#endif
		clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

bool playcount_play_counts(double length, double listened) {
	if (length < COUNT_MIN_LENGTH) {
		return false;
	}
	double enough = length / 2 < COUNT_ENOUGH ? length / 2 : COUNT_ENOUGH;
	return listened >= enough;
}

static void end_play(void) {
	if (play.file[0]) {
		play.file[0] = '\0';
	}
	play.was_playing = false;
}

static void start_play(const char *file, double position, bool skip, double t) {
	snprintf(play.file, sizeof(play.file), "%s", file);
	play.skip = skip;
	play.counted = false;
	play.was_playing = true;
	play.listened = 0;
	play.last_tick = t;
	play.last_position = position;
	play.duration = 0;
}

static void tick_cb(lv_timer_t *timer) {
	(void)timer;
	char file[512];
	audio_get_current_file(file, sizeof(file));
	bool playing = audio_get_status() == AUDIO_STATUS_PLAYING;
	double position = 0.0, duration = 0.0;
	audio_get_progress(&position, &duration);
	bool skip = radio_is_active() || audiobook_is_playing() || podcastcache_is_episode(file);

	double t = boot_seconds();
	bool same = play.file[0] && strcmp(play.file, file) == 0;
	bool again = same && position < AGAIN_NEAR_START_SECS && position + AGAIN_BACK_SECS < play.last_position;

	if (playing && file[0] && (!same || again)) {
		start_play(file, position, skip, t);
	} else if (!same) {
		end_play();
	} else {
		if (playing && play.was_playing) {
			double step = t - play.last_tick;
			if (step > 0 && step < STEP_MAX_SECS) {
				play.listened += step;
			}
		}
		play.was_playing = playing;
		play.last_tick = t;
		play.last_position = position;
	}

	bool live = play.file[0] != '\0';
	bool counts = false;
	if (live) {
		if (duration > 0) {
			play.duration = duration;
		}
		counts = !play.skip && playcount_play_counts(play.duration, play.listened);
		if (counts && !play.counted) {
			play.counted = true;
			library_note_play(play.file);
		}
	}

	// The media servers are told what plays of theirs (msrvsync.c): every
	// second.
	msrvsync_tick(file, audio_get_status(), position, duration);
}

void playcount_init(void) { lv_timer_create(tick_cb, TICK_MS, NULL); }
