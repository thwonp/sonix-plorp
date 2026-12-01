#ifndef ABSSYNC_H
#define ABSSYNC_H

#include <stdbool.h>
#include <stddef.h>

// The bridge between the audiobook index and Audiobookshelf: a book whose
// folder holds the ".abs" marker of the signed-in account (see abs.h) is an
// Audiobookshelf book, and its places go to the server as they are saved.
//
// The index knows nothing of this: abssync registers itself as the index's
// observer (audiobookdb_set_observer) and works out, from the marker, the
// book's time -- the lengths of the files before the one playing, plus the
// second in it -- which is what the server counts in.
//
//   a save (pause, seek, stop, leaving the book)  sent at once
//   a checkpoint while it plays                    sent every 15 s at most
//   finished / unfinished                          sent at once
//
// A place of 0 s is never sent: it is what a stop or a finished book leaves
// behind, not where anyone got to.

void abssync_init(void);

// Forgets the cached marker (a card change).
void abssync_forget(void);

// The item id and whether this is the signed-in account's copy.
bool abssync_book_item(const char *book, char *id, size_t id_size);

// Before a book is opened: whether the server has a place for it that another
// device made since this player last looked. Worker thread (it asks the
// server, for at most `timeout_secs`). Returns
//
//   0  play from this player's own place
//   1  the server's place wins: `file_out` at `*seconds_out`
//   2  the server says it was finished: now marked finished here too
//
// Either way the server's lastUpdate is now seen, and the finished mark here
// follows the server's. Nothing of this is sent back.
int abssync_server_place(const char *book, char *file_out, size_t file_size, double *seconds_out, int timeout_secs);

// The book time of `file` at `seconds` and the book's length. False for a book
// that is not an Audiobookshelf one, or a file not in its marker.
bool abssync_book_time(const char *book, const char *file, double seconds, char *id, size_t id_size,
					   double *book_seconds, double *duration);

// Mark finished / unfinished from the Audiobookshelf book page: locally when
// the book is on the card (`book` non-NULL), and on the server either way.
void abssync_mark(const char *id, const char *book, double duration, bool finished);

#endif /* ABSSYNC_H */
