#ifndef JELLYFIN_H
#define JELLYFIN_H

#include <stdbool.h>
#include <stddef.h>

#include "src/system/streaming/msrv.h"

// Jellyfin: the msrv backend for a Jellyfin server (10.x and 12.x).
//
// The server is given as an address on the home network ("192.168.0.2:8096")
// and, optionally, a second one for when the player is away ("illmatic:8096",
// a tailnet name). Requests try the home address first and the second only
// when the first does not answer, so a player at home never spends CPU on
// WireGuard; both must turn out to be the same server.
//
// Signing in is Quick Connect (a code approved from any signed-in Jellyfin
// app) or a user name and password. The token is kept in the settings, section
// [jellyfin], together with the user and the chosen library.

extern const msrv_ops_t jellyfin_ops;

void jellyfin_init(void);

// The settings page's view of things. Strings are copied out.
typedef struct {
	char server[160];
	char tailnet[160];
	char server_name[96];
	char user[96];
	char library_name[96];
	int quality;	// 0 = original, else MP3 kbps
	int dl_quality; // downloads, the same way
	bool signed_in;
} jellyfin_info_t;
void jellyfin_info(jellyfin_info_t *out);

// Set the addresses. Changing the home address signs out: it may be another
// server. Either may be empty (the second usually is).
void jellyfin_set_server(const char *server);
void jellyfin_set_tailnet(const char *tailnet);
void jellyfin_set_quality(int kbps);
void jellyfin_set_download_quality(int kbps);

// Checks that the address answers as a Jellyfin server and remembers which
// server it is. Worker thread. Fills `name` with the server's name.
bool jellyfin_probe(char *name, size_t name_size);

// Quick Connect. begin() returns the code to show; poll() answers true once
// it was approved (and then signs in), false while waiting or on failure
// (`*failed` tells them apart). Worker thread.
bool jellyfin_qc_begin(char *code, size_t code_size);
bool jellyfin_qc_poll(bool *failed);

bool jellyfin_login_password(const char *user, const char *password);
void jellyfin_logout(void);

// The music libraries the user can see. The first entry is "all music" (empty
// id) when there are two or more. Worker thread.
#define JELLYFIN_MAX_LIBRARIES 16
typedef struct {
	char id[MSRV_ID_MAX];
	char name[96];
} jellyfin_library_t;
int jellyfin_libraries(jellyfin_library_t *out, int max);
void jellyfin_set_library(const char *id, const char *name);

#endif
