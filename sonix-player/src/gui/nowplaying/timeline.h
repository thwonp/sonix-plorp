#ifndef TIMELINE_H
#define TIMELINE_H

#include "src/gui/shell/gui.h"

#include "lvgl/lvgl.h"

// The Timeline of what is playing now -- a podcast episode or an audiobook:
// its plays, pauses and Up Next hand-overs, newest first. A tap goes back to
// that spot. Opened from the player's overflow menu, so each episode and each
// book has its own.

typedef enum {
	TIMELINE_PLAY = 0,
	TIMELINE_PAUSE = 1,
	TIMELINE_UPNEXT = 2, // an episode ended and Up Next started this one
} timeline_kind_t;

typedef struct {
	timeline_kind_t kind;
	long long at;	  // unix time; 0 when the clock was not set
	char file[512];	  // the file it happened in
	double seconds;	  // and the second in it
	char label[64];	  // where in the book, as a bookmark names it; may be empty
} timeline_row_t;

// Fills `out` with up to `max` rows, newest first; returns how many.
typedef int (*timeline_load_fn)(timeline_row_t *out, int max);
// Goes to a row's spot.
typedef void (*timeline_go_fn)(const timeline_row_t *row);

void timeline_init(gui_config_t *cfg);

// Closes the player sheet and shows the rows `load` gives; back returns to
// the player.
void timeline_open(timeline_load_fn load, timeline_go_fn go);

// The rows shown at most.
#define TIMELINE_SHOWN 100

#endif /* TIMELINE_H */
