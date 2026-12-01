#ifndef WELCOME_H
#define WELCOME_H

#include "src/gui/shell/gui.h"

#include "lvgl/lvgl.h"

#include <stdbool.h>

// The first thing seen on a freshly started device: a welcome greeting cycling
// through the shipped languages, and a button to begin.
//
// It asks nothing. The start button leads on to the Wi-Fi and the clock when
// the time is not known yet.

void welcome_init(gui_config_t *cfg);

// Shows the page. The start button closes it and opens the next step itself,
// so the caller has nothing to chain.
void welcome_show_first_boot(void);

// True on a device that has never been greeted.
bool welcome_needed(void);

#endif /* WELCOME_H */
