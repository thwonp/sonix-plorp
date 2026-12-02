#include "streaming.h"

#include "lvgl/lvgl.h"

#include "src/gui/library/abspage.h"
#include "src/gui/shell/gridpage.h"
#include "src/gui/shell/icons.h"
#include "src/gui/streaming/jellyfinsetup.h"
#include "src/gui/streaming/plexsetup.h"
#include "src/gui/streaming/msrvpage.h"
#include "src/gui/streaming/podcastpage.h"
#include "src/gui/shell/settingsrow.h"
#include "src/system/streaming/jellyfin.h"
#include "src/system/streaming/plex.h"

lv_obj_t *streaming_screen;

// The media-server tiles all open the one msrvpage, each with its own server.
static void open_jellyfin(void) { msrvpage_open(&jellyfin_ops, jellyfinsetup_open); }
static void open_plex(void) { msrvpage_open(&plex_ops, plexsetup_open); }

void streaming_init(gui_config_t *cfg) {
	podcastpage_init(cfg);
	msrvpage_init(cfg);
	jellyfinsetup_init(cfg, msrvpage_source_changed);
	plexsetup_init(cfg, msrvpage_source_changed);

	const grid_entry_t entries[] = {
		{"jellyfin", &icon_menu_jellyfin, NULL, open_jellyfin},
		{"plex", &icon_menu_plex, NULL, open_plex},
		{"podcasts", &icon_menu_podcast, &podcast_screen, NULL},
		{"abs_audiobookshelf", &icon_menu_audiobookshelf, NULL, abspage_open},
	};

	// Two columns and three rows of tile, exactly like Music and Wireless, so a
	// tile here is the same size as a tile there; unused cells stay empty rather
	// than the tiles growing to fill them.
	gridpage_build(streaming_screen, cfg, entries, (int)(sizeof(entries) / sizeof(entries[0])), 2, 3, true);

	settingsrow_title(streaming_screen, cfg, "streaming");
}
