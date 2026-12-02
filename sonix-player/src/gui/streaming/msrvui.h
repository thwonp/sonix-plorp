#ifndef MSRVUI_H
#define MSRVUI_H

#include <stdbool.h>

#include "lvgl/lvgl.h"
#include "src/gui/shell/gui.h"

// The pieces the media servers' settings pages (jellyfinsetup, plexsetup)
// have in common: work run off the interface thread, a text entry screen, the
// quality pills and the "enter this code elsewhere" screen.

void msrvui_init(gui_config_t *cfg);

// Runs `work(arg)` on a short-lived thread, then `done(ok, arg)` on the
// interface thread. `busy_key`, when given, shows a busy toast meanwhile.
void msrvui_run(const char *busy_key, bool (*work)(void *), void (*done)(bool, void *), void *arg);

// One field and the keyboard. `accept` gets the text on the interface thread,
// after the screen has gone back to `back`.
void msrvui_entry_open(const char *title_key, const char *note_key, const char *text, lv_obj_t *back,
					   void (*accept)(const char *text));

// A user name and a password. `accept` gets both on the interface thread; the
// screen stays up, and the caller switches away when the sign-in worked (and
// wipes its copy of the password). An empty user name is refused here.
void msrvui_login_open(const char *title_key, void (*accept)(const char *user, const char *password));

// A quality card (Original, MP3 320/256/192/128) for a settings page, under
// the heading `title_key` with `note_key` below: streaming and downloads each
// have one.
typedef struct msrvui_quality msrvui_quality_t;
msrvui_quality_t *msrvui_quality_card(lv_obj_t *container, const char *title_key, const char *note_key,
									  int (*get)(void), void (*set)(int kbps));
void msrvui_quality_refresh(msrvui_quality_t *q);

// A code to enter elsewhere (Jellyfin Quick Connect, plex.tv/link), polled
// every few seconds on a worker until `poll` says done or failed, for at most
// five minutes. `poll` returns true when done; sets *failed to give up.
// `finished(ok)` runs on the interface thread at the end, the screen having
// gone back to `back`.
void msrvui_code_open(const char *title_key, const char *note_key, const char *code, lv_obj_t *back,
					  bool (*poll)(bool *failed), void (*finished)(bool ok));

// A search page: the field, a pill for each of `kind_count` (at most 3) kinds
// of result, the keyboard. OK calls `accept` with the kind picked (0 first)
// and the text, when there is text. Jellyfin/Plex and Audiobookshelf.
typedef struct msrvui_search msrvui_search_t;
msrvui_search_t *msrvui_search_create(gui_config_t *cfg, const char *placeholder_key, const char *const *kind_keys,
									  int kind_count, void (*accept)(int kind, const char *text));
// Shows it, emptied, with the keyboard up.
void msrvui_search_open(msrvui_search_t *s);

#endif
