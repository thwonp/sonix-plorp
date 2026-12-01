#ifndef TAILSCALE_H
#define TAILSCALE_H

#include <stdbool.h>
#include <stddef.h>

// Tailscale: puts the player on the owner's tailnet, so a Jellyfin, Plex or
// Audiobookshelf server at home can be reached from anywhere.
//
// The R1's kernel has no TUN driver, so tailscaled runs in userspace
// networking and nothing on the device sees the tailnet by itself. The
// player's own requests reach it through tailscaled's outbound HTTP proxy
// instead: http.c asks tailscale_route() for every connection and tunnels the
// tailnet ones with CONNECT. Everything else goes out directly as before.
//
// tailscaled (about 18 MB) does not fit in the firmware image. The first time
// the switch goes on it is downloaded into /usr/data/tailscale, checked
// against the SHA-256 this build carries, and kept there: the user data
// partition survives reboots and firmware updates, and a factory reset, which
// empties it, rightly forgets the tailnet as well.

typedef enum {
	TS_OFF,		   // the switch is off
	TS_INSTALLING, // downloading tailscaled; see `percent`
	TS_STARTING,   // the daemon is starting or not connected yet
	TS_LOGIN,	   // waiting for a sign-in: `url` holds the link once there is one
	TS_RUNNING,	   // on the tailnet: `ip` holds the player's 100.x address
	TS_FAILED,	   // could not be installed or started; the switch stays on
} ts_state_t;

typedef struct {
	ts_state_t state;
	int percent;	 // TS_INSTALLING: 0-100, or -1 when the size is unknown
	char ip[48];	 // TS_RUNNING
	char name[128];	 // TS_RUNNING: the name on the tailnet ("sonix-plorp-r1")
	char url[256];	 // TS_LOGIN: the sign-in link, empty until the server gives one
	char error[128]; // TS_FAILED: why, for the page
} ts_status_t;

// At startup: starts the worker, and the daemon if the switch was left on.
void tailscale_init(void);

bool tailscale_enabled(void);

// The switch. Returns at once: installing, starting and stopping happen on the
// worker thread, and the page follows them through tailscale_status().
void tailscale_set_enabled(bool on);

// A snapshot of what the worker last saw. Any thread.
void tailscale_status(ts_status_t *out);

// Signs the player out of the tailnet (the next start asks for a sign-in
// again). Returns at once.
void tailscale_logout(void);

// Whether a connection to `host` goes through the tailnet: true while
// Tailscale is running and `host` is a 100.64.0.0/10 address, a *.ts.net name
// or a single-label name (MagicDNS, "illmatic"). `proxy_host` and
// `proxy_port` are then where to send the CONNECT. Any thread.
bool tailscale_route(const char *host, char *proxy_host, size_t proxy_host_size, int *proxy_port);

#endif
