#ifndef SLEEPTIMER_H
#define SLEEPTIMER_H

#include <stdbool.h>

// The sleep timer: playback pauses by itself after a while, and the device
// then goes to standby on its own idle timer (power.c: a pause is not
// activity). One timer for music, books and podcasts alike; the Game Boy and
// the Bluetooth receiver are not counted -- the player never says they play.
//
// It counts only while something plays. With "Pause/Play resets the timer" on
// (the default) every start of playback begins a full stretch: somebody who
// presses play is awake. With it off, a pause holds what is left and play
// carries on from there. Either way, once the time has run out, the next play
// begins a full stretch rather than stopping again at once.
//
// Counted against the monotonic clock, so a slow tick with the screen dark
// loses nothing. Kept in [power]: sleep_timer, sleep_timer_minutes,
// sleep_timer_reset.

// Reads the config (and, the first time, the old music timer's settings).
void sleeptimer_init(void);

bool sleeptimer_enabled(void);
void sleeptimer_set_enabled(bool on);

// How long a stretch is, in minutes. Zero means no time chosen, which arms
// nothing.
int sleeptimer_minutes(void);
void sleeptimer_set_minutes(int minutes);

// Whether a pause and play begin a full stretch again.
bool sleeptimer_resets(void);
void sleeptimer_set_resets(bool on);

// Switched on and given a length.
bool sleeptimer_armed(void);

// Told by the player at every change of playback state. A short stop is not a
// pause: the gap between two tracks reads as stopped, and must not begin a
// new stretch; it holds what is left. A stop of more than five seconds (the
// queue ran out, and somebody came back) counts as a pause.
typedef enum {
	SLEEPTIMER_STOPPED,
	SLEEPTIMER_PAUSED,
	SLEEPTIMER_PLAYING,
} sleeptimer_state_t;
void sleeptimer_note(sleeptimer_state_t state);

// True while it is counting down.
bool sleeptimer_running(void);

// True exactly once, on the tick the time runs out. The caller pauses.
bool sleeptimer_expired(void);

#endif /* SLEEPTIMER_H */
