#ifndef PLEX_H
#define PLEX_H

#include <stdbool.h>
#include <stddef.h>

#include "src/system/streaming/msrv.h"

// Plex: the msrv backend for a Plex Media Server.
//
// Signing in is a PIN: the player shows a code, the user enters it at
// plex.tv/link. The account's servers then come from plex.tv, each with the
// addresses it can be reached at; the player tries them in this order: the
// home network (plain http to the LAN address first, then Plex's own https
// name for it), an optional away address typed by the user (a tailnet name),
// then Plex's remote address and its relay. Each must answer as the server
// that was chosen.
//
// What is kept (plex_session.ini, next to the settings): the account token,
// the chosen server with its own token and addresses, the music library and
// the quality.

extern const msrv_ops_t plex_ops;

void plex_init(void);

typedef struct {
	char server_name[96];
	char tailnet[160];
	char user[96];
	char library_name[96];
	int quality;	// 0 = original, else MP3 kbps
	int dl_quality; // downloads, the same way
	bool signed_in;
	bool have_server;
} plex_info_t;
void plex_info(plex_info_t *out);

void plex_set_tailnet(const char *tailnet);
void plex_set_quality(int kbps);
void plex_set_download_quality(int kbps);

// PIN sign-in. begin() gives the code to enter at plex.tv/link; poll() is true
// once it was entered (and the account is then signed in), false while
// waiting or on failure (`*failed`). Worker thread.
bool plex_pin_begin(char *code, size_t code_size);
bool plex_pin_poll(bool *failed);
void plex_logout(void);

// The account's servers. Worker thread. -1 on failure.
#define PLEX_MAX_SERVERS 12
typedef struct {
	char id[64];
	char name[96];
	bool owned;
} plex_server_t;
int plex_servers(plex_server_t *out, int max);
// Chooses one of the servers plex_servers() last listed.
bool plex_set_server(const char *id);

// The chosen server's music libraries. Worker thread. -1 on failure.
#define PLEX_MAX_LIBRARIES 16
typedef struct {
	char id[MSRV_ID_MAX];
	char name[96];
} plex_library_t;
int plex_libraries(plex_library_t *out, int max);
void plex_set_library(const char *id, const char *name);

#endif
