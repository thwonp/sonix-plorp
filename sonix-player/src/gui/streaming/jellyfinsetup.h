#ifndef JELLYFINSETUP_H
#define JELLYFINSETUP_H

#include "lvgl/lvgl.h"
#include "src/gui/shell/gui.h"

// Jellyfin's settings page: server addresses, signing in (Quick Connect or
// password), library, quality, signing out. `changed` is called on the
// interface thread whenever what can be browsed may have changed.
extern lv_obj_t *jellyfinsetup_screen;

void jellyfinsetup_init(gui_config_t *cfg, void (*changed)(void));
void jellyfinsetup_open(void);

#endif
