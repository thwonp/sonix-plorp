#ifndef MSRVPAGE_H
#define MSRVPAGE_H

#include <stdbool.h>

#include "src/gui/shell/gui.h"
#include "src/system/streaming/msrv.h"

#include "lvgl/lvgl.h"

// The media-server pages (Jellyfin, Plex): home, search and one reused list,
// shared by every server. Which server is browsed is a pointer set by
// msrvpage_open(); what plays is found from the track's own cache path, so a
// queue from one server keeps playing while another is browsed.
void msrvpage_init(gui_config_t *cfg);

// Shows `ops`'s home. `open_settings` opens that server's settings page.
void msrvpage_open(const msrv_ops_t *ops, void (*open_settings)(void));

// Sign-in, sign-out or library change: rebuild the home of the source shown.
void msrvpage_source_changed(void);

// Opens an album's track list for the server named by `tag` ("Show album").
// False when that server is unknown or not ready.
bool msrvpage_open_album(const char *tag, const char *album_id, const char *title);

// "Add to playlist" for one server track (Now Playing): the server's own
// playlist picker, which returns to `back` once a playlist is chosen and to
// the player when backed out of. False
// when the server is unknown or not signed in.
bool msrvpage_add_track_to_playlist(const char *tag, const char *track_id, lv_obj_t *back);

extern lv_obj_t *msrv_home_screen;
extern lv_obj_t *msrv_list_screen;

#endif /* MSRVPAGE_H */
