#ifndef ABS_H
#define ABS_H

#include <stdbool.h>
#include <stddef.h>

// Audiobookshelf: the books of an Audiobookshelf server (2.x), browsed live,
// downloaded to the card to be played by the ordinary audiobook player, and
// their places kept in step with the server's both ways.
//
// The server is an address on the home network ("192.168.0.2:13378") and,
// optionally, a second one for away ("illmatic:13378", a tailnet name). The
// home one is tried first, the second only when it does not answer, and the
// second only counts when it turns out to serve this account's library.
//
// Signing in is a user name and password, which buys an access token and a
// refresh token (Audiobookshelf 2.26+). The access token runs out; a 401 is
// answered by one refresh and the request tried again. The refresh rotates the
// refresh token. Everything is kept in abs_session.ini next to the settings,
// written whole through a temporary file; the places this player has seen
// and the places still to send are kept beside it in abs_sync.tsv.
//
// Everything that talks to the server blocks: worker threads only.

#define ABS_ID_MAX 64

// The Audiobooks folder downloads go to: <root>/Audiobooks. NULL or "" when
// there is no card, which also stops a running download.
void abs_set_root(const char *card_root);

void abs_init(void);

typedef struct {
	char server[160];
	char tailnet[160];
	char user[96];
	char library_name[96];
	bool signed_in;
	bool several_libraries; // the library row then lets the user pick
} abs_info_t;
void abs_info(abs_info_t *out);

// Signed in and a library chosen.
bool abs_ready(void);

// A language key saying why the last call on THIS thread failed, or NULL.
const char *abs_last_error(void);

// Changing the home address signs out: it may be another server.
void abs_set_server(const char *server);
void abs_set_tailnet(const char *tailnet);

// Whether an address answers as Audiobookshelf. Worker thread.
bool abs_probe(void);

// Signs in and picks the library (the account's default book library, else
// the first). Worker thread.
bool abs_login(const char *user, const char *password);
void abs_logout(void);

#define ABS_MAX_LIBRARIES 8
typedef struct {
	char id[ABS_ID_MAX];
	char name[96];
} abs_library_t;
// The book libraries. Worker thread. -1 on failure.
int abs_libraries(abs_library_t *out, int max);
void abs_set_library(const char *id, const char *name);

// ---------------------------------------------------------------------------
// Lists, a page at a time
// ---------------------------------------------------------------------------

typedef enum {
	ABS_L_CONTINUE,		// the account's continue-listening shelf (one page)
	ABS_L_LIBRARY,		// every book, by title
	ABS_L_SERIES,		// the series
	ABS_L_AUTHORS,		// the authors, by name (one page)
	ABS_L_SERIES_BOOKS, // arg: the series id
	ABS_L_AUTHOR_BOOKS, // arg: the author id
	// Searches, arg: the text. Matched here, ignoring case, a listing page at a
	// time: the server's own search sends every book whole (megabytes).
	ABS_L_SEARCH_BOOKS,	  // title or author
	ABS_L_SEARCH_SERIES,  // name
	ABS_L_SEARCH_AUTHORS, // name
} abs_list_t;

typedef enum {
	ABS_ITEM_BOOK,
	ABS_ITEM_SERIES,
	ABS_ITEM_AUTHOR,
} abs_item_kind_t;

typedef struct {
	abs_item_kind_t kind;
	char id[ABS_ID_MAX];
	char title[160];
	char author[128]; // books only
	int duration;	  // books, seconds
	int count;		  // series and authors: how many books
} abs_item_t;

bool abs_list(abs_list_t list, const char *arg, int offset, int limit, abs_item_t *out, int *count, bool *more);

// A book's cover at `px` wide. Uses the address the lists found; false before
// any list was loaded. Covers need no token.
bool abs_cover_url(const char *id, int px, char *url, size_t size);

// ---------------------------------------------------------------------------
// One book
// ---------------------------------------------------------------------------

typedef struct {
	char ino[32];
	char ext[12]; // ".m4b"
	double duration;
	long long size;
} abs_file_t;

typedef struct {
	char id[ABS_ID_MAX];
	char title[160];
	char author[128];
	char narrator[128];
	char series[160];
	char *description; // malloc'd, may be NULL
	double duration;
	long long size;
	int file_count;
	abs_file_t *files; // malloc'd: the audio files in play order, excluded ones left out
	bool has_progress;
	double progress_time;
	bool finished;
} abs_book_t;

// Worker thread. abs_book_free() after, also on failure.
bool abs_book_get(const char *id, abs_book_t *out);
void abs_book_free(abs_book_t *b);

// ---------------------------------------------------------------------------
// The copy on the card
//
// <root>/Audiobooks/<author>/<title>/ holding the audio files -- "<title>.<ext>"
// for a book in one file, "NNN <title>.<ext>" for several -- and a ".abs" file
// naming the item, the account and each file's length:
//
//   id=<item id>
//   user=<user id>
//   file=<seconds>\t<file name>     one per file, in order
//
// The scan skips dot files, so the marker never shows up as a book.
// ---------------------------------------------------------------------------

#define ABS_MARKER ".abs"
#define ABS_MARKER_FILES_MAX 1000

typedef struct {
	char id[ABS_ID_MAX];
	char user[ABS_ID_MAX];
	int count;
	char (*names)[160]; // malloc'd
	double *durations;	// malloc'd
	double total;
} abs_marker_t;

// Reads `dir`/.abs. abs_marker_free() after a true answer.
bool abs_marker_read(const char *dir, abs_marker_t *m);
void abs_marker_free(abs_marker_t *m);

// The book's folder on the card, and whether it holds this item's copy.
bool abs_local_dir(const char *id, const char *author, const char *title, char *dir, size_t size);
bool abs_is_downloaded(const char *id, const char *author, const char *title);

// Deletes the copy (only a folder carrying this item's marker) and drops it
// from the audiobook index. Blocks briefly.
bool abs_delete_local(const char *id, const char *author, const char *title);

// The signed-in account's user id, "" when signed out: whether a marker is
// this account's.
void abs_user_id(char *out, size_t size);

// ---------------------------------------------------------------------------
// Downloading, one book at a time
//
// Each file into <root>/Audiobooks/.abs-dl/<id>/ (a dot folder: the scan
// passes it by), then the folder moved whole into place, the marker written
// and the folder added to the audiobook index. A failed download leaves the
// files that did arrive for the next try; a cancelled one is deleted.
// ---------------------------------------------------------------------------

typedef enum {
	ABS_DL_IDLE,
	ABS_DL_RUNNING,
	ABS_DL_DONE,
	ABS_DL_FAILED,
	ABS_DL_CANCELLED,
} abs_dl_state_t;

typedef struct {
	abs_dl_state_t state;
	char id[ABS_ID_MAX];
	int file;  // 1-based, the one being fetched
	int files; // how many
	long long done;
	long long total;
	const char *error; // a language key on failure, or NULL
} abs_dl_status_t;

// False, starting nothing, while another runs, with no card or nothing to get.
bool abs_download_start(const abs_book_t *b);
void abs_download_cancel(void);
void abs_download_status(abs_dl_status_t *out);
// Back to idle after a finished, failed or cancelled download was shown.
void abs_download_acknowledge(void);
bool abs_download_busy(void);

// ---------------------------------------------------------------------------
// Places
//
// The rule, from Muse+: no clocks compared. After this player sends a place
// it reads the server's lastUpdate back and keeps it as "seen" for the book.
// When a book is opened the server's place wins only if its lastUpdate is not
// the one seen -- another device moved it since -- and is then seen too.
//
// Sends go through one thread, one waiting place per book (a newer replaces
// it). One the server did not take (no network, no answer) is kept, at most
// sixteen, one per book, and sent again once the network is back -- unless the
// server's lastUpdate has moved past what was known when it was kept: another
// device listened on meanwhile, and its place stands.
// ---------------------------------------------------------------------------

// The server's place for a book: 1 found, 0 none, -1 no answer. Worker.
int abs_progress_get(const char *id, double *current, bool *finished, long long *last_update, int timeout_secs);

long long abs_seen(const char *id);
void abs_seen_set(const char *id, long long last_update);

// Queues a place to send. `now`: a pause, a stop, a mark -- also written to
// the internal memory at once if it has to be kept.
void abs_push(const char *id, double current, double duration, bool finished, bool now);

// True while a request or a send is under way, for the Wi-Fi parking.
bool abs_network_wanted(void);

#endif /* ABS_H */
