/** \file
 *
 *  \brief Ladybug monitor JSON-RPC target — M1 scope.
 *
 *  \copyright Copyright 2026 Ladybug project
 *
 *  Mirrors gdb.c structurally: one blocking-accept pthread, BSD sockets,
 *  pthread_mutex / pthread_cond run-state gate consulted by the machine's
 *  per-frame run() callback. Line-delimited JSON-RPC 2.0 framing.
 *
 *  M1 capabilities: hello notification, get_run_state, run, pause. No memory,
 *  no registers, no breakpoints. See wiki/implementation/xroar-monitor.md.
 */

#include "top-config.h"

#define _POSIX_C_SOURCE 200112L
#define _DEFAULT_SOURCE
#define _BSD_SOURCE
#define _DARWIN_C_SOURCE

#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/time.h>

#ifndef WINDOWS32
#include <fcntl.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/types.h>
#else
#include <winsock2.h>
#include <windows.h>
#include <ws2tcpip.h>
#endif

#include "cJSON.h"
#include "logging.h"
#include "machine.h"
#include "monitor.h"
#include "xalloc.h"

/* ----------------------------------------------------------------------- */

struct monitor_interface_private {
	struct machine *machine;

	/* Networking */
	int listenfd;
	struct addrinfo *info;
	pthread_t sock_thread;
	int sockfd;

	/* Run-state gate */
	enum monitor_run_state run_state;
	pthread_mutex_t run_state_mt;
	pthread_cond_t run_state_cv;

	/* Bound endpoint, for logging only */
	char *bound_host;
	char *bound_port;
};

static void *handle_tcp_sock(void *sptr);

/* ----------------------------------------------------------------------- */
/* Endpoint string parsing                                                 */
/* ----------------------------------------------------------------------- */

/* Accepts "port", "host:port", or "[ipv6]:port". host_out / port_out are
 * xmalloc'd on success and must be freed by the caller. */
static int parse_endpoint(const char *endpoint, char **host_out, char **port_out) {
	if (!endpoint || !*endpoint) {
		*host_out = xstrdup("127.0.0.1");
		*port_out = xstrdup("17654");
		return 0;
	}
	if (endpoint[0] == '[') {
		const char *close = strchr(endpoint, ']');
		if (!close || close[1] != ':') return -1;
		size_t hlen = (size_t)(close - endpoint - 1);
		*host_out = xmalloc(hlen + 1);
		memcpy(*host_out, endpoint + 1, hlen);
		(*host_out)[hlen] = 0;
		*port_out = xstrdup(close + 2);
		return 0;
	}
	const char *colon = strrchr(endpoint, ':');
	if (!colon) {
		*host_out = xstrdup("127.0.0.1");
		*port_out = xstrdup(endpoint);
		return 0;
	}
	size_t hlen = (size_t)(colon - endpoint);
	*host_out = xmalloc(hlen + 1);
	memcpy(*host_out, endpoint, hlen);
	(*host_out)[hlen] = 0;
	*port_out = xstrdup(colon + 1);
	return 0;
}

/* ----------------------------------------------------------------------- */
/* Construction / destruction                                              */
/* ----------------------------------------------------------------------- */

struct monitor_interface *monitor_interface_new(const char *endpoint,
                                                int halt_on_start,
                                                struct machine *m) {
	if (!m) return NULL;

	char *host = NULL, *port = NULL;
	if (parse_endpoint(endpoint, &host, &port) < 0) {
		LOG_MOD_WARN("monitor", "bad -monitor endpoint: %s\n", endpoint);
		return NULL;
	}

	struct monitor_interface_private *mip = xmalloc(sizeof(*mip));
	*mip = (struct monitor_interface_private){0};
	mip->machine = m;
	mip->listenfd = -1;
	mip->sockfd = -1;
	mip->run_state = halt_on_start ? monitor_run_state_halted
	                               : monitor_run_state_running;
	mip->bound_host = host;
	mip->bound_port = port;

	struct addrinfo hints;
	memset(&hints, 0, sizeof(hints));
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_family = AF_UNSPEC;
	hints.ai_flags = AI_PASSIVE;
	if (getaddrinfo(host, port, &hints, &mip->info) != 0 || !mip->info) {
		LOG_MOD_WARN("monitor", "getaddrinfo %s:%s failed\n", host, port);
		goto failed;
	}

	mip->listenfd = socket(mip->info->ai_family, mip->info->ai_socktype, mip->info->ai_protocol);
	if (mip->listenfd < 0) {
		LOG_MOD_WARN("monitor", "socket() failed\n");
		goto failed;
	}
	int one = 1;
	setsockopt(mip->listenfd, SOL_SOCKET, SO_REUSEADDR, (void const *)&one, sizeof(one));

	if (bind(mip->listenfd, mip->info->ai_addr, mip->info->ai_addrlen) < 0) {
		LOG_MOD_WARN("monitor", "bind %s:%s failed\n", host, port);
		goto failed;
	}
	if (listen(mip->listenfd, 1) < 0) {
		LOG_MOD_WARN("monitor", "listen() failed\n");
		goto failed;
	}

	pthread_mutex_init(&mip->run_state_mt, NULL);
	pthread_cond_init(&mip->run_state_cv, NULL);
	pthread_create(&mip->sock_thread, NULL, handle_tcp_sock, mip);

	LOG_MOD_DEBUG(1, "monitor", "listening on %s:%s (%s on start)\n",
	              host, port, halt_on_start ? "halted" : "running");

	return (struct monitor_interface *)mip;

failed:
	if (mip->listenfd >= 0) close(mip->listenfd);
	if (mip->info) freeaddrinfo(mip->info);
	free(mip->bound_host);
	free(mip->bound_port);
	free(mip);
	return NULL;
}

void monitor_interface_free(struct monitor_interface *mi) {
	struct monitor_interface_private *mip = (struct monitor_interface_private *)mi;
	if (!mip) return;
	pthread_cancel(mip->sock_thread);
	pthread_join(mip->sock_thread, NULL);
	if (mip->sockfd >= 0) close(mip->sockfd);
	if (mip->listenfd >= 0) close(mip->listenfd);
	if (mip->info) freeaddrinfo(mip->info);
	/* If we shut down while halted, release any waiter so the emu thread
	 * can return cleanly (the machine is being torn down anyway). */
	pthread_mutex_lock(&mip->run_state_mt);
	mip->run_state = monitor_run_state_running;
	pthread_cond_broadcast(&mip->run_state_cv);
	pthread_mutex_unlock(&mip->run_state_mt);
	pthread_mutex_destroy(&mip->run_state_mt);
	pthread_cond_destroy(&mip->run_state_cv);
	free(mip->bound_host);
	free(mip->bound_port);
	free(mip);
}

/* ----------------------------------------------------------------------- */
/* Run-state gate (called by coco3_run on the emu thread)                  */
/* ----------------------------------------------------------------------- */

enum monitor_run_state monitor_run_lock(struct monitor_interface *mi) {
	struct monitor_interface_private *mip = (struct monitor_interface_private *)mi;
	pthread_mutex_lock(&mip->run_state_mt);
	if (mip->run_state == monitor_run_state_halted) {
		/* Bounded wait so the emu thread can yield to the UI for input
		 * events; the host UI still wants to pump while we're halted. */
		struct timeval tv;
		gettimeofday(&tv, NULL);
		tv.tv_usec += 20000;
		tv.tv_sec += (tv.tv_usec / 1000000);
		tv.tv_usec %= 1000000;
		struct timespec ts;
		ts.tv_sec = tv.tv_sec;
		ts.tv_nsec = tv.tv_usec * 1000;
		pthread_cond_timedwait(&mip->run_state_cv, &mip->run_state_mt, &ts);
	}
	return mip->run_state;
}

void monitor_run_unlock(struct monitor_interface *mi) {
	struct monitor_interface_private *mip = (struct monitor_interface_private *)mi;
	pthread_mutex_unlock(&mip->run_state_mt);
}

/* Called from the socket thread to flip the gate. */
static void monitor_set_state(struct monitor_interface_private *mip,
                              enum monitor_run_state st) {
	pthread_mutex_lock(&mip->run_state_mt);
	mip->run_state = st;
	pthread_cond_broadcast(&mip->run_state_cv);
	pthread_mutex_unlock(&mip->run_state_mt);
}

static enum monitor_run_state monitor_get_state(struct monitor_interface_private *mip) {
	pthread_mutex_lock(&mip->run_state_mt);
	enum monitor_run_state st = mip->run_state;
	pthread_mutex_unlock(&mip->run_state_mt);
	return st;
}

/* ----------------------------------------------------------------------- */
/* JSON-RPC framing                                                        */
/* ----------------------------------------------------------------------- */

/* Send a single line-terminated JSON object. Frees the cJSON object. */
static int send_json(int fd, cJSON *obj) {
	char *s = cJSON_PrintUnformatted(obj);
	cJSON_Delete(obj);
	if (!s) return -1;
	size_t len = strlen(s);
	int rc = 0;
	if (write(fd, s, len) != (ssize_t)len) rc = -1;
	else if (write(fd, "\n", 1) != 1) rc = -1;
	free(s);
	return rc;
}

/* read_line return codes */
#define RL_EOF       (-1)
#define RL_OVERFLOW  (-2)
#define RL_IOERR     (-3)
#define MONITOR_LINE_MAX 65536
static ssize_t read_line(int fd, char *buf, size_t cap) {
	size_t n = 0;
	while (n + 1 < cap) {
		char c;
		ssize_t r = read(fd, &c, 1);
		if (r == 0) return RL_EOF;
		if (r < 0) {
			if (errno == EINTR) continue;
			return RL_IOERR;
		}
		if (c == '\r') continue;
		if (c == '\n') { buf[n] = 0; return (ssize_t)n; }
		buf[n++] = c;
	}
	/* Line too long — discard the rest until newline and signal overflow. */
	while (1) {
		char c;
		ssize_t r = read(fd, &c, 1);
		if (r <= 0) break;
		if (c == '\n') break;
	}
	buf[cap - 1] = 0;
	return RL_OVERFLOW;
}

/* Build a JSON-RPC error object (caller still sets id). */
static cJSON *make_error(int code, const char *message) {
	cJSON *err = cJSON_CreateObject();
	cJSON_AddNumberToObject(err, "code", code);
	cJSON_AddStringToObject(err, "message", message);
	return err;
}

static cJSON *make_reply_envelope(cJSON *id_in) {
	cJSON *env = cJSON_CreateObject();
	cJSON_AddStringToObject(env, "jsonrpc", "2.0");
	if (id_in) {
		cJSON_AddItemToObject(env, "id", cJSON_Duplicate(id_in, 1));
	} else {
		cJSON_AddNullToObject(env, "id");
	}
	return env;
}

/* ----------------------------------------------------------------------- */
/* Per-connection handler                                                  */
/* ----------------------------------------------------------------------- */

static void send_hello(int fd, struct monitor_interface_private *mip) {
	cJSON *root = cJSON_CreateObject();
	cJSON_AddStringToObject(root, "jsonrpc", "2.0");
	cJSON_AddStringToObject(root, "method", "hello");
	cJSON *params = cJSON_CreateObject();
	cJSON_AddStringToObject(params, "xroar_version", PACKAGE_VERSION);
	cJSON_AddStringToObject(params, "monitor_protocol_version", MONITOR_PROTOCOL_VERSION);
	cJSON_AddStringToObject(params, "machine_name", "coco3");
	cJSON_AddStringToObject(params, "run_state",
	                        monitor_get_state(mip) == monitor_run_state_halted
	                            ? "halted" : "running");
	cJSON_AddItemToObject(root, "params", params);
	(void)send_json(fd, root);
}

/* Dispatch a single request object. Returns 0 on normal handling, -1 if the
 * connection should be torn down. */
static int dispatch_request(int fd, struct monitor_interface_private *mip,
                            cJSON *req) {
	cJSON *id = cJSON_GetObjectItem(req, "id");
	cJSON *jsonrpc = cJSON_GetObjectItem(req, "jsonrpc");
	cJSON *method = cJSON_GetObjectItem(req, "method");

	if (!cJSON_IsString(jsonrpc) || strcmp(jsonrpc->valuestring, "2.0") != 0
	    || !cJSON_IsString(method)) {
		cJSON *env = make_reply_envelope(id);
		cJSON_AddItemToObject(env, "error", make_error(-32600, "invalid request"));
		return send_json(fd, env);
	}

	const char *m = method->valuestring;

	if (strcmp(m, "get_run_state") == 0) {
		cJSON *env = make_reply_envelope(id);
		cJSON *result = cJSON_CreateObject();
		cJSON_AddStringToObject(result, "state",
		                        monitor_get_state(mip) == monitor_run_state_halted
		                            ? "halted" : "running");
		cJSON_AddItemToObject(env, "result", result);
		return send_json(fd, env);
	}

	if (strcmp(m, "run") == 0) {
		monitor_set_state(mip, monitor_run_state_running);
		cJSON *env = make_reply_envelope(id);
		cJSON *result = cJSON_CreateObject();
		cJSON_AddBoolToObject(result, "ok", 1);
		cJSON_AddItemToObject(env, "result", result);
		return send_json(fd, env);
	}

	if (strcmp(m, "pause") == 0) {
		monitor_set_state(mip, monitor_run_state_halted);
		cJSON *env = make_reply_envelope(id);
		cJSON *result = cJSON_CreateObject();
		cJSON_AddBoolToObject(result, "ok", 1);
		cJSON_AddItemToObject(env, "result", result);
		return send_json(fd, env);
	}

	cJSON *env = make_reply_envelope(id);
	cJSON_AddItemToObject(env, "error", make_error(-32601, "method not found"));
	return send_json(fd, env);
}

static void handle_connection(int fd, struct monitor_interface_private *mip) {
	int flag = 1;
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (void const *)&flag, sizeof(flag));

	send_hello(fd, mip);

	char *line = xmalloc(MONITOR_LINE_MAX);
	for (;;) {
		ssize_t n = read_line(fd, line, MONITOR_LINE_MAX);
		if (n == RL_OVERFLOW) {
			cJSON *env = make_reply_envelope(NULL);
			cJSON_AddItemToObject(env, "error",
			                      make_error(-32700, "line too long"));
			if (send_json(fd, env) < 0) break;
			continue;
		}
		if (n < 0) break; /* RL_EOF or RL_IOERR */
		if (n == 0) continue; /* blank line — protocol noise */
		cJSON *req = cJSON_Parse(line);
		if (!req) {
			cJSON *env = make_reply_envelope(NULL);
			cJSON_AddItemToObject(env, "error", make_error(-32700, "parse error"));
			if (send_json(fd, env) < 0) break;
			continue;
		}
		int rc = dispatch_request(fd, mip, req);
		cJSON_Delete(req);
		if (rc < 0) break;
	}
	free(line);
}

/* ----------------------------------------------------------------------- */
/* Accept thread                                                           */
/* ----------------------------------------------------------------------- */

static void *handle_tcp_sock(void *sptr) {
	struct monitor_interface_private *mip = sptr;

	for (;;) {
		socklen_t ai_addrlen = mip->info->ai_addrlen;

		/* Select-with-timeout so pthread_cancel can take us down. */
		while (1) {
			fd_set fds;
			struct timeval tv;
			FD_ZERO(&fds);
			FD_SET(mip->listenfd, &fds);
			tv.tv_sec = 0;
			tv.tv_usec = 200000;
			pthread_testcancel();
			int r = select(mip->listenfd + 1, &fds, NULL, NULL, &tv);
			if (r > 0) {
				mip->sockfd = accept(mip->listenfd, mip->info->ai_addr, &ai_addrlen);
				break;
			}
		}

		if (mip->sockfd < 0) {
			LOG_MOD_WARN("monitor", "accept() failed\n");
			continue;
		}

		LOG_MOD_DEBUG(1, "monitor", "client connected\n");
		handle_connection(mip->sockfd, mip);
		close(mip->sockfd);
		mip->sockfd = -1;
		LOG_MOD_DEBUG(1, "monitor", "client disconnected (run-state preserved)\n");
		/* Plan §Lifecycle: last-client-disconnect-while-halted leaves CPU
		 * halted. We deliberately do NOT auto-resume here. */
	}
	return NULL;
}
