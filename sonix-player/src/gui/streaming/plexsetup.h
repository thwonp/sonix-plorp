#ifndef PLEXSETUP_H
#define PLEXSETUP_H

#include "lvgl/lvgl.h"
#include "src/gui/shell/gui.h"

// Plex's settings page: signing in with a PIN, the server, an away address,
// the library, quality, signing out. `changed` runs on the interface thread
// whenever what can be browsed may have changed.
extern lv_obj_t *plexsetup_screen;

void plexsetup_init(gui_config_t *cfg, void (*changed)(void));
void plexsetup_open(void);

#endif
