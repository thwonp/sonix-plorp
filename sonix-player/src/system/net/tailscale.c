#define _GNU_SOURCE 1

#include "tailscale.h"

#include "src/system/core/config.h"
#include "src/system/core/json.h"
#include "src/system/core/sha256.h"
#include "src/system/net/http.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

// ---------------------------------------------------------------------------
// What is installed where
// ---------------------------------------------------------------------------

// The build: tailscaled 1.104.7, GOARCH=mipsle GOMIPS=softfloat, userspace
// networking only (no osrouter, iptables or DNS manager: nothing on the device
// would use them), no CLI (this file speaks the LocalAPI), plus the outbound
// proxy. Published as a release asset of this repository; the hash is of the
// uncompressed binary.
#define TS_VERSION "1.104.7"
#define TS_URL "https://github.com/thwonp/sonix-plorp/releases/download/tailscale-" TS_VERSION "/tailscaled-mipsle.gz"
#define TS_SHA256 "33b29419b35c8ead177d5d654691ceb2890f096472255190bdd5d6cbe388d2d4"

#define TS_DIR "/usr/data/tailscale"
#define TS_BIN TS_DIR "/tailscaled"
#define TS_STATE_DIR TS_DIR "/state"
#define TS_SOCKET "/tmp/tailscaled.sock"
#define TS_PROXY_HOST "127.0.0.1"
#define TS_PROXY_PORT 1055
#define TS_HOSTNAME "sonix-plorp-r1"

#define CFG_SECTION "tailscale"

// How often the worker looks at the daemon while the switch is on. The page
// polls the snapshot, not the daemon, so this is the only LocalAPI traffic.
#define POLL_SECS 2
// A sign-in link is asked for again at most this often while none has come.
#define LOGIN_RETRY_SECS 30
// The daemon dying this many times in a row is a fault, not a hiccup.
#define MAX_RESTARTS 3

// ---------------------------------------------------------------------------
// Shared state
// ---------------------------------------------------------------------------

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
static bool want_on;
static bool want_logout;
static bool retry_failed; // the switch was turned on again after a failure
static ts_status_t status;

// Read by tailscale_route() on every connection: a plain flag, no lock.
static volatile bool running;

static void set_status(ts_state_t state, int percent, const char *error) {
	pthread_mutex_lock(&lock);
	status.state = state;
	status.percent = percent;
	if (state != TS_RUNNING) {
		status.ip[0] = '\0';
		status.name[0] = '\0';
	}
	if (state != TS_LOGIN) {
		status.url[0] = '\0';
	}
	snprintf(status.error, sizeof(status.error), "%s", error ? error : "");
	pthread_mutex_unlock(&lock);
	running = state == TS_RUNNING;
}

// ---------------------------------------------------------------------------
// The daemon process
// ---------------------------------------------------------------------------

static pid_t child = -1; // the one this player started, for reaping

// The pid of a live tailscaled, wherever it came from (a leftover from a
// previous run counts), or -1. Zombies do not count.
static pid_t find_daemon(void) {
	if (child > 0) {
		waitpid(child, NULL, WNOHANG); // reap it if it has exited
	}
	DIR *d = opendir("/proc");
	if (!d) {
		return -1;
	}
	pid_t found = -1;
	struct dirent *de;
	while (found < 0 && (de = readdir(d)) != NULL) {
		if (de->d_name[0] < '1' || de->d_name[0] > '9') {
			continue;
		}
		char path[300], buf[256];
		snprintf(path, sizeof(path), "/proc/%s/stat", de->d_name);
		FILE *f = fopen(path, "r");
		if (!f) {
			continue;
		}
		size_t n = fread(buf, 1, sizeof(buf) - 1, f);
		fclose(f);
		buf[n] = '\0';
		// "pid (comm) S ..."
		char *open = strchr(buf, '(');
		char *close_paren = strrchr(buf, ')');
		if (!open || !close_paren || close_paren[1] != ' ') {
			continue;
		}
		*close_paren = '\0';
		if (strcmp(open + 1, "tailscaled") == 0 && close_paren[2] != 'Z') {
			found = (pid_t)atoi(de->d_name);
		}
	}
	closedir(d);
	return found;
}

static bool start_daemon(void) {
	pid_t pid = fork();
	if (pid < 0) {
		perror("tailscale: fork");
		return false;
	}
	if (pid == 0) {
		// The child must not keep the player's descriptors (the framebuffer,
		// input devices, the audio device, sockets) alive.
		setsid();
		for (int fd = 3; fd < 1024; fd++) {
			close(fd);
		}
		int devnull = open("/dev/null", O_RDWR);
		if (devnull >= 0) {
			dup2(devnull, 0);
			dup2(devnull, 1);
			dup2(devnull, 2);
		}
		if (chdir(TS_DIR) != 0) {
			_exit(127);
		}
		setenv("HOME", TS_DIR, 1);
		setenv("TS_LOGS_DIR", TS_DIR, 1);
		execl(TS_BIN, "tailscaled", "--tun=userspace-networking", "--statedir=" TS_STATE_DIR,
			  "--socket=" TS_SOCKET, "--outbound-http-proxy-listen=" TS_PROXY_HOST ":1055", "--no-logs-no-support",
			  (char *)NULL);
		_exit(127);
	}
	child = pid;
	printf("tailscale: started tailscaled (pid %d)\n", (int)pid);
	return true;
}

static void stop_daemon(void) {
	pid_t pid = find_daemon();
	if (pid < 0) {
		return;
	}
	kill(pid, SIGTERM);
	for (int i = 0; i < 30 && find_daemon() == pid; i++) {
		usleep(100000);
	}
	if (find_daemon() == pid) {
		kill(pid, SIGKILL);
		usleep(100000);
		find_daemon();
	}
	printf("tailscale: stopped tailscaled\n");
}

// ---------------------------------------------------------------------------
// LocalAPI: HTTP/1.0 over the daemon's unix socket
// ---------------------------------------------------------------------------

#define LAPI_MAX (128 * 1024)

// Returns the HTTP status (0 when the daemon does not answer) and, when `body`
// is given, the response body, which the caller frees.
static int lapi(const char *method, const char *path, const char *req_body, char **body) {
	if (body) {
		*body = NULL;
	}
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		return 0;
	}
	struct timeval tv = {.tv_sec = 5, .tv_usec = 0};
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	struct sockaddr_un addr = {.sun_family = AF_UNIX};
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", TS_SOCKET);
	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
		close(fd);
		return 0;
	}

	const char *b = req_body ? req_body : "";
	char head[512];
	int n = snprintf(head, sizeof(head),
					 "%s %s HTTP/1.0\r\nHost: local-tailscaled.sock\r\nSec-Tailscale: localapi\r\n"
					 "Content-Type: application/json\r\nContent-Length: %d\r\n\r\n",
					 method, path, (int)strlen(b));
	if (send(fd, head, (size_t)n, MSG_NOSIGNAL) != n ||
		(b[0] && send(fd, b, strlen(b), MSG_NOSIGNAL) != (ssize_t)strlen(b))) {
		close(fd);
		return 0;
	}

	char *buf = malloc(LAPI_MAX + 1);
	if (!buf) {
		close(fd);
		return 0;
	}
	size_t len = 0;
	ssize_t r;
	while (len < LAPI_MAX && (r = recv(fd, buf + len, LAPI_MAX - len, 0)) > 0) {
		len += (size_t)r;
	}
	close(fd);
	buf[len] = '\0';

	int code = 0;
	if (sscanf(buf, "HTTP/%*d.%*d %d", &code) != 1) {
		free(buf);
		return 0;
	}
	char *start = strstr(buf, "\r\n\r\n");
	if (body && start) {
		*body = strdup(start + 4);
	}
	free(buf);
	return code;
}

// Wants to be on the tailnet, under this player's name. Sent before a
// sign-in, so the node appears as "sonix-plorp-r1" rather than "localhost".
static void lapi_want_running(void) {
	lapi("PATCH", "/localapi/v0/prefs",
		 "{\"WantRunningSet\":true,\"WantRunning\":true,\"HostnameSet\":true,\"Hostname\":\"" TS_HOSTNAME "\"}",
		 NULL);
}

// Reads the backend state into the snapshot. False when the daemon did not
// answer.
static bool poll_daemon(time_t *last_login_ask) {
	char *body = NULL;
	if (lapi("GET", "/localapi/v0/status?peers=false", NULL, &body) != 200 || !body) {
		free(body);
		return false;
	}
	json_doc_t doc;
	if (!json_parse(body, &doc)) {
		free(body);
		return false;
	}
	int root = json_root(&doc);
	char state[32] = "", auth_url[256] = "", ip[48] = "", name[128] = "";
	json_obj_str(&doc, root, "BackendState", state, sizeof(state));
	json_obj_str(&doc, root, "AuthURL", auth_url, sizeof(auth_url));
	json_str(&doc, json_path(&doc, root, "Self.TailscaleIPs.0"), ip, sizeof(ip));
	json_obj_str(&doc, json_get(&doc, root, "Self"), "HostName", name, sizeof(name));
	json_free(&doc);
	free(body);

	if (strcmp(state, "Running") == 0) {
		set_status(TS_RUNNING, 0, NULL);
		pthread_mutex_lock(&lock);
		snprintf(status.ip, sizeof(status.ip), "%s", ip);
		snprintf(status.name, sizeof(status.name), "%s", name);
		pthread_mutex_unlock(&lock);
		return true;
	}

	if (strcmp(state, "NeedsLogin") == 0 || strcmp(state, "NeedsMachineAuth") == 0) {
		time_t now = time(NULL);
		if (!auth_url[0] && now - *last_login_ask >= LOGIN_RETRY_SECS) {
			*last_login_ask = now;
			lapi_want_running();
			lapi("POST", "/localapi/v0/login-interactive", NULL, NULL);
		}
		set_status(TS_LOGIN, 0, NULL);
		pthread_mutex_lock(&lock);
		snprintf(status.url, sizeof(status.url), "%s", auth_url);
		pthread_mutex_unlock(&lock);
		return true;
	}

	// "Stopped": signed in, but not wanting to run (as after a sign-out from
	// another client). The switch says on, so on it goes.
	if (strcmp(state, "Stopped") == 0) {
		lapi_want_running();
	}
	set_status(TS_STARTING, 0, NULL);
	return true;
}

// ---------------------------------------------------------------------------
// Installing the daemon
// ---------------------------------------------------------------------------

static bool file_sha256(const char *path, char out[SHA256_HEX_LEN]) {
	FILE *f = fopen(path, "rb");
	if (!f) {
		return false;
	}
	sha256_ctx c;
	sha256_init(&c);
	char buf[16384];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
		sha256_update(&c, buf, n);
	}
	fclose(f);
	sha256_final_hex(&c, out);
	return true;
}

// Downloads, unpacks and checks tailscaled. `err` gets a language key.
static bool install(const char **err) {
	// Copied: this runs on the worker, and the config store may change under it.
	// The two keys are there for testing a build from another address.
	char url[512], want[SHA256_HEX_LEN + 1];
	snprintf(url, sizeof(url), "%s", config_get(CFG_SECTION, "download_url", TS_URL));
	snprintf(want, sizeof(want), "%s", config_get(CFG_SECTION, "download_sha256", TS_SHA256));
	const char *gz = TS_DIR "/tailscaled.gz.part";
	const char *part = TS_DIR "/tailscaled.part";

	mkdir(TS_DIR, 0755);
	mkdir(TS_STATE_DIR, 0700);
	set_status(TS_INSTALLING, 0, NULL);
	printf("tailscale: downloading %s\n", url);

	http_stream_t st;
	if (!http_stream_open(&st, url, 20)) {
		*err = "tailscale_download_failed";
		return false;
	}
	FILE *f = fopen(gz, "wb");
	if (!f) {
		http_stream_close(&st);
		*err = "tailscale_no_space";
		return false;
	}
	long total = st.content_length, done = 0;
	char buf[16384];
	int n;
	bool ok = true;
	while ((n = http_stream_read(&st, buf, sizeof(buf))) > 0) {
		if (fwrite(buf, 1, (size_t)n, f) != (size_t)n) {
			*err = "tailscale_no_space";
			ok = false;
			break;
		}
		done += n;
		set_status(TS_INSTALLING, total > 0 ? (int)(done * 100 / total) : -1, NULL);
		pthread_mutex_lock(&lock);
		bool cancelled = !want_on;
		pthread_mutex_unlock(&lock);
		if (cancelled) {
			ok = false;
			*err = NULL;
			break;
		}
	}
	if (ok && (n < 0 || (total > 0 && done != total))) {
		*err = "tailscale_download_failed";
		ok = false;
	}
	http_stream_close(&st);
	if (fclose(f) != 0 && ok) {
		*err = "tailscale_no_space";
		ok = false;
	}

	if (ok) {
		// BusyBox's gunzip: the paths are fixed, nothing here comes from outside.
		ok = system("gunzip -c " TS_DIR "/tailscaled.gz.part > " TS_DIR "/tailscaled.part") == 0;
		if (!ok) {
			*err = "tailscale_no_space";
		}
	}
	unlink(gz);

	char got[SHA256_HEX_LEN];
	if (ok && (!file_sha256(part, got) || strcmp(got, want) != 0)) {
		printf("tailscale: checksum %s, wanted %s\n", got, want);
		*err = "tailscale_check_failed";
		ok = false;
	}
	if (ok && (chmod(part, 0755) != 0 || rename(part, TS_BIN) != 0)) {
		*err = "tailscale_no_space";
		ok = false;
	}
	if (!ok) {
		unlink(part);
	}
	sync();
	return ok;
}

// ---------------------------------------------------------------------------
// The worker
// ---------------------------------------------------------------------------

static void *worker(void *arg) {
	(void)arg;
	time_t last_login_ask = 0;
	int restarts = 0;
	bool failed = false;

	for (;;) {
		pthread_mutex_lock(&lock);
		bool on = want_on, logout = want_logout;
		want_logout = false;
		if (retry_failed) {
			retry_failed = false;
			failed = false;
			restarts = 0;
		}
		pthread_mutex_unlock(&lock);

		if (!on) {
			stop_daemon();
			set_status(TS_OFF, 0, NULL);
			failed = false;
			restarts = 0;
		} else if (!failed) {
			const char *err = NULL;
			if (access(TS_BIN, X_OK) != 0 && !install(&err)) {
				if (err) {
					printf("tailscale: install failed (%s)\n", err);
					set_status(TS_FAILED, 0, err);
					failed = true;
				}
			} else if (find_daemon() < 0) {
				if (restarts >= MAX_RESTARTS) {
					set_status(TS_FAILED, 0, "tailscale_daemon_failed");
					failed = true;
				} else {
					restarts++;
					last_login_ask = 0;
					set_status(TS_STARTING, 0, NULL);
					start_daemon();
				}
			} else {
				if (logout) {
					lapi("POST", "/localapi/v0/logout", NULL, NULL);
					last_login_ask = 0;
				}
				if (poll_daemon(&last_login_ask)) {
					restarts = 0;
				}
			}
		}

		// Off: sleep until the switch moves. On: look again in a moment.
		pthread_mutex_lock(&lock);
		if (want_on == on && !want_logout && !retry_failed) {
			if (on) {
				struct timespec until;
				clock_gettime(CLOCK_REALTIME, &until);
				until.tv_sec += POLL_SECS;
				pthread_cond_timedwait(&wake, &lock, &until);
			} else {
				pthread_cond_wait(&wake, &lock);
			}
		}
		pthread_mutex_unlock(&lock);
	}
	return NULL;
}

// ---------------------------------------------------------------------------
// Public
// ---------------------------------------------------------------------------

void tailscale_init(void) {
	want_on = config_get_bool(CFG_SECTION, "enabled", false);
	status.state = TS_OFF;
	pthread_t t;
	if (pthread_create(&t, NULL, worker, NULL) == 0) {
		pthread_detach(t);
	}
}

bool tailscale_enabled(void) {
	pthread_mutex_lock(&lock);
	bool on = want_on;
	pthread_mutex_unlock(&lock);
	return on;
}

void tailscale_set_enabled(bool on) {
	config_set_bool(CFG_SECTION, "enabled", on);
	config_save();
	pthread_mutex_lock(&lock);
	want_on = on;
	if (on) {
		retry_failed = true;
	}
	pthread_cond_signal(&wake);
	pthread_mutex_unlock(&lock);
}

void tailscale_status(ts_status_t *out) {
	pthread_mutex_lock(&lock);
	*out = status;
	pthread_mutex_unlock(&lock);
}

void tailscale_logout(void) {
	pthread_mutex_lock(&lock);
	want_logout = true;
	pthread_cond_signal(&wake);
	pthread_mutex_unlock(&lock);
}

static bool is_cgnat_literal(const char *host) {
	unsigned a, b, c, d;
	char tail;
	if (sscanf(host, "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) != 4) {
		return false;
	}
	return a == 100 && (b & 0xC0) == 64;
}

static bool ends_with(const char *s, const char *suffix) {
	size_t ls = strlen(s), lx = strlen(suffix);
	return ls >= lx && strcasecmp(s + ls - lx, suffix) == 0;
}

bool tailscale_route(const char *host, char *proxy_host, size_t proxy_host_size, int *proxy_port) {
	if (!running || !host || !host[0]) {
		return false;
	}
	bool tailnet = is_cgnat_literal(host) || ends_with(host, ".ts.net") || ends_with(host, ".ts.net.") ||
				   (strchr(host, '.') == NULL && strchr(host, ':') == NULL && strcasecmp(host, "localhost") != 0);
	if (!tailnet) {
		return false;
	}
	snprintf(proxy_host, proxy_host_size, "%s", TS_PROXY_HOST);
	*proxy_port = TS_PROXY_PORT;
	return true;
}
