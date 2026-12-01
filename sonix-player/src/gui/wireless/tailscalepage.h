#ifndef TAILSCALEPAGE_H
#define TAILSCALEPAGE_H

#include "lvgl/lvgl.h"
#include "src/gui/shell/gui.h"

extern lv_obj_t *tailscale_screen;

void tailscale_page_init(gui_config_t *cfg);

#endif
