#ifndef ABSPAGE_H
#define ABSPAGE_H

#include "src/gui/shell/gui.h"

#include "lvgl/lvgl.h"

// Audiobookshelf, inside the Audiobooks section: a home (continue listening,
// library, series, authors), one reused list, a book page (download, play,
// delete, mark finished) and the settings page (server, away address, sign
// in, library, sign out).
//
// Browsing is live, a page of 50 at a time; nothing of the server's library is
// kept on the player. A book is played from its downloaded copy, through the
// ordinary audiobook player.

void abspage_init(gui_config_t *cfg);
void abspage_open(void);
// Its settings page (also reached from the Audiobooks options).
void abspage_open_settings(void);

extern lv_obj_t *abs_home_screen;

#endif /* ABSPAGE_H */
