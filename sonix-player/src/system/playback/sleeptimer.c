#include "sleeptimer.h"

#include <stdio.h>
#include <time.h>

#include "src/system/core/config.h"

// A whole day, which is the most the two wheels can be set to and well past
// anything anybody means by a sleep timer. The clamp is here so a hand-edited
// config cannot arm something that never expires.
#define SLEEP_MAX_MINUTES (23 * 60 + 59)

#define SECTION "power"

static bool enabled;
static int minutes;
static bool resets = true;

static bool playing;
static bool paused; // since the last play: a pause, not a stop
static long long stopped_ms; // when playback last stopped (not paused); 0: not since
// A stop longer than this is not the gap between two tracks: somebody comes
// back to a player that ran out, and that counts as a pause.
#define TRACK_GAP_MS 5000
static bool counting;
static long long remaining_ms; // what is left of the stretch; 0: none begun
static long long last_ms;

static long long now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int clamp_minutes(int m) {
	if (m < 0) {
		return 0;
	}
	return m > SLEEP_MAX_MINUTES ? SLEEP_MAX_MINUTES : m;
}

void sleeptimer_init(void) {
	// Before there was one timer there were three; the music one's switch and
	// length carry over, once.
	if (config_get_int(SECTION, "sleep_timer_minutes", -1) < 0) {
		config_set_int(SECTION, "sleep_timer", config_get_int("player", "sleep_timer", 0) != 0 ? 1 : 0);
		config_set_int(SECTION, "sleep_timer_minutes", clamp_minutes((int)config_get_int("player", "sleep_minutes", 0)));
		config_save();
	}
	enabled = config_get_int(SECTION, "sleep_timer", 0) != 0;
	minutes = clamp_minutes((int)config_get_int(SECTION, "sleep_timer_minutes", 0));
	resets = config_get_int(SECTION, "sleep_timer_reset", 1) != 0;
	playing = false;
	paused = false;
	stopped_ms = 0;
	counting = false;
	remaining_ms = 0;
}

bool sleeptimer_enabled(void) { return enabled; }
int sleeptimer_minutes(void) { return minutes; }
bool sleeptimer_resets(void) { return resets; }
bool sleeptimer_armed(void) { return enabled && minutes > 0; }
bool sleeptimer_running(void) { return counting; }

// Takes the time since the last look off what is left.
static void count_down(void) {
	long long now = now_ms();
	long long elapsed = now - last_ms;
	last_ms = now;
	if (elapsed > 0) {
		remaining_ms -= elapsed;
	}
}

// A new stretch from the settings as they now stand: switching it on, or a new
// length, means that long from now.
static void restart(void) {
	remaining_ms = sleeptimer_armed() ? (long long)minutes * 60000 : 0;
	counting = playing && remaining_ms > 0;
	last_ms = now_ms();
}

void sleeptimer_set_enabled(bool on) {
	if (on == enabled) {
		return;
	}
	enabled = on;
	config_set_int(SECTION, "sleep_timer", on ? 1 : 0);
	config_save();
	restart();
}

void sleeptimer_set_minutes(int m) {
	m = clamp_minutes(m);
	if (m == minutes) {
		return;
	}
	minutes = m;
	config_set_int(SECTION, "sleep_timer_minutes", m);
	config_save();
	restart();
}

void sleeptimer_set_resets(bool on) {
	if (on == resets) {
		return;
	}
	resets = on;
	config_set_int(SECTION, "sleep_timer_reset", on ? 1 : 0);
	config_save();
}

void sleeptimer_note(sleeptimer_state_t state) {
	bool now_playing = state == SLEEPTIMER_PLAYING;
	if (state == SLEEPTIMER_PAUSED) {
		paused = true;
	}
	if (now_playing == playing) {
		return;
	}
	playing = now_playing;
	if (!playing) {
		stopped_ms = state == SLEEPTIMER_STOPPED ? now_ms() : 0;
		if (counting) {
			count_down();
			counting = false;
		}
		return;
	}
	bool was_paused = paused || (stopped_ms > 0 && now_ms() - stopped_ms > TRACK_GAP_MS);
	paused = false;
	stopped_ms = 0;
	if (!sleeptimer_armed()) {
		return;
	}
	if ((resets && was_paused) || remaining_ms <= 0) {
		remaining_ms = (long long)minutes * 60000;
	}
	counting = true;
	last_ms = now_ms();
	fprintf(stderr, "sleeptimer: counting, %lld s left\n", remaining_ms / 1000);
}

bool sleeptimer_expired(void) {
	if (!counting) {
		return false;
	}
	count_down();
	if (remaining_ms > 0) {
		return false;
	}
	counting = false;
	remaining_ms = 0;
	fprintf(stderr, "sleeptimer: time is up; pausing\n");
	return true;
}
