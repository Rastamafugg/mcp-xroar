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
#include <signal.h>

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

#include "auto_kbd.h"
#include "breakpoint.h"
#include "cJSON.h"
#include "logging.h"
#include "machine.h"
#include "mc6809/mc6809.h"
#include "monitor.h"
#include "part.h"
#include "ram.h"
#include "tcc1014/tcc1014.h"
#include "xalloc.h"
#include "xroar.h"

/* ----------------------------------------------------------------------- */

/* M4 — breakpoint table. Singly-linked list, monotonic id. */
struct monitor_bp {
	struct monitor_bp *next;
	unsigned id;
	uint16_t addr;
};

/* M6a — watchpoint table. WPs share the bp_session trap with BPs; on fire
 * they currently surface as reason="breakpoint" with bp_id=0 in
 * wait_for_stop (no PC-based distinction since WP fires on access addr,
 * not PC). list_watchpoints lets clients enumerate. */
struct monitor_wp {
	struct monitor_wp *next;
	unsigned id;
	uint16_t addr_lo, addr_hi;
	unsigned type;  /* BP_WP_WRITE / BP_WP_READ / BP_WP_ACCESS */
};

/* M6a — event kinds. Bitmask so a single events.subscribe call sets/clears
 * multiple kinds atomically. */
enum monitor_event_kind {
	MONITOR_EV_VBORD       = 1u << 0,
	MONITOR_EV_BP          = 1u << 1,
	MONITOR_EV_RESET       = 1u << 2,
	MONITOR_EV_STATE_LOADED= 1u << 3,
	MONITOR_EV_MACHINE_CH  = 1u << 4,
};

/* M6a — per-client connection state. Lives on the heap; owned by its
 * worker thread; linked into mip->clients_head under mip->clients_mt. */
struct monitor_client {
	struct monitor_client *next, *prev;
	struct monitor_interface_private *mip;
	pthread_t tid;
	int fd;
	pthread_mutex_t write_mt;   /* serializes bytes on this fd */
	unsigned sub_mask;          /* events.subscribe filter (enum monitor_event_kind) */
	unsigned dropped_events;    /* trylock failures, diagnostic */
};

/* M4 — last stop reason captured by the emu thread; consumed by
 * wait_for_stop / get_run_state. */
enum monitor_stop_reason {
	MONITOR_STOP_NONE = 0,
	MONITOR_STOP_PAUSE,
	MONITOR_STOP_BREAKPOINT,
	MONITOR_STOP_STEP,
};

struct monitor_interface_private {
	struct machine *machine;
	struct MC6809 *cpu;
	struct TCC1014 *gime;          /* M3: GIME shadow access (may be NULL) */
	struct ram *ram;               /* M3: physical-space RAM (may be NULL) */
	struct bp_session *bps;        /* M4: shared with gdb (may be NULL)    */

	/* Networking */
	int listenfd;
	struct addrinfo *info;
	pthread_t sock_thread;

	/* M6a: per-client registry */
	struct monitor_client *clients_head;
	pthread_mutex_t clients_mt;
	pthread_cond_t clients_done_cv;
	int shutting_down;

	/* M6a: chained delegate state for vbord (TCC1014 signal_fs). Single
	 * instance: we assume at most one monitor_interface per XRoar process. */
	struct {
		void (*prev_func)(void *, _Bool);
		void *prev_sptr;
		_Bool installed;
	} fs_chain;

	/* Run-state gate */
	enum monitor_run_state run_state;
	pthread_mutex_t run_state_mt;
	pthread_cond_t run_state_cv;

	/* M4: stop tracking + step-pending count, all guarded by run_state_mt */
	enum monitor_stop_reason last_stop;
	uint16_t last_stop_pc;
	unsigned last_stop_bp_id;
	int step_pending;

	/* M4: breakpoint table, guarded by run_state_mt while halted (writes
	 * are halted-only per plan). */
	struct monitor_bp *bps_head;
	unsigned next_bp_id;
	/* M6a: watchpoint table (same locking discipline). */
	struct monitor_wp *wps_head;
	unsigned next_wp_id;

	/* Bound endpoint, for logging only */
	char *bound_host;
	char *bound_port;
};

static void *handle_tcp_sock(void *sptr);
/* If write_mt is non-NULL, serializes the JSON object + newline as one atomic
 * write under the lock; ensures emu-thread events and client replies don't
 * interleave bytes on the same fd. Pass NULL for unsynchronized writes used
 * during shutdown when the per-client mutex is being torn down. */
static int send_json(int fd, pthread_mutex_t *write_mt, cJSON *obj);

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
                                                struct machine *m,
                                                struct bp_session *bps) {
	if (!m) return NULL;

	char *host = NULL, *port = NULL;
	if (parse_endpoint(endpoint, &host, &port) < 0) {
		LOG_MOD_WARN("monitor", "bad -monitor endpoint: %s\n", endpoint);
		return NULL;
	}

	struct MC6809 *cpu = (struct MC6809 *)part_component_by_id_is_a(&m->part, "CPU", "MC6809");
	if (!cpu) {
		LOG_MOD_WARN("monitor", "MC6809 CPU not found - not enabling monitor\n");
		free(host); free(port);
		return NULL;
	}

	/* GIME and RAM are optional in v1 — only the coco3 wires monitor today,
	 * and even there gracefully degrade if XRoar's part graph changes. */
	struct TCC1014 *gime = (struct TCC1014 *)part_component_by_id_is_a(&m->part, "GIME", "TCC1014");
	struct ram *ram = (struct ram *)part_component_by_id_is_a(&m->part, "RAM", "ram");

	struct monitor_interface_private *mip = xmalloc(sizeof(*mip));
	*mip = (struct monitor_interface_private){0};
	mip->machine = m;
	mip->cpu = cpu;
	mip->gime = gime;
	mip->ram = ram;
	mip->bps = bps;
	mip->next_bp_id = 1;
	mip->next_wp_id = 1;
	mip->listenfd = -1;
	mip->run_state = halt_on_start ? monitor_run_state_halted
	                               : monitor_run_state_running;
	mip->bound_host = host;
	mip->bound_port = port;

	/* A client that connects and immediately disconnects (e.g. a readiness
	 * probe) can leave a write() in send_hello / event broadcast racing
	 * against a closed socket. Without this, that write() raises SIGPIPE and
	 * the default disposition kills the whole XRoar process. Ignore it
	 * process-wide so the write() instead returns -1/EPIPE, which the send
	 * paths already treat as best-effort / connection-dead. */
#ifndef WINDOWS32
	signal(SIGPIPE, SIG_IGN);
#endif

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
	if (listen(mip->listenfd, 8) < 0) {
		LOG_MOD_WARN("monitor", "listen() failed\n");
		goto failed;
	}

	pthread_mutex_init(&mip->run_state_mt, NULL);
	pthread_cond_init(&mip->run_state_cv, NULL);
	pthread_mutex_init(&mip->clients_mt, NULL);
	pthread_cond_init(&mip->clients_done_cv, NULL);

	/* Chain TCC1014 signal_fs to receive vbord (rising-edge) ticks for the
	 * monitor's event channel. Saves the existing delegate (coco3's gime_fs)
	 * and re-installs it after pushing our event. Single-instance assumption:
	 * we expect at most one monitor_interface per XRoar process. */
	if (gime) {
		mip->fs_chain.prev_func = gime->signal_fs.func;
		mip->fs_chain.prev_sptr = gime->signal_fs.sptr;
		mip->fs_chain.installed = 1;
		extern void monitor_fs_chain_handler(void *sptr, _Bool level);
		gime->signal_fs.func = monitor_fs_chain_handler;
		gime->signal_fs.sptr = mip;
	}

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

/* M6a: broadcast a JSON-RPC notification to all subscribed clients.
 *
 *   - Renders the event once with cJSON_PrintUnformatted.
 *   - Walks the clients list under clients_mt.
 *   - For each client whose sub_mask matches `kind`, *tries* to lock
 *     write_mt non-blocking. If held (the client is mid-reply send), the
 *     event is dropped and dropped_events incremented — vbord at 60 Hz
 *     can't be allowed to stall the emu thread on a slow consumer.
 *   - Always frees the rendered string.
 *
 * `evt_owned` is consumed (deleted) by this function.
 */
static void send_event_to_subscribers(struct monitor_interface_private *mip,
                                      unsigned kind, cJSON *evt_owned) {
	char *s = cJSON_PrintUnformatted(evt_owned);
	cJSON_Delete(evt_owned);
	if (!s) return;
	size_t slen = strlen(s);
	pthread_mutex_lock(&mip->clients_mt);
	for (struct monitor_client *c = mip->clients_head; c; c = c->next) {
		if (!(c->sub_mask & kind)) continue;
		if (pthread_mutex_trylock(&c->write_mt) != 0) {
			c->dropped_events++;
			continue;
		}
		ssize_t w1 = write(c->fd, s, slen);
		ssize_t w2 = write(c->fd, "\n", 1);
		(void)w1; (void)w2;  /* best-effort; client may have died */
		pthread_mutex_unlock(&c->write_mt);
	}
	pthread_mutex_unlock(&mip->clients_mt);
	free(s);
}

/* Build a simple event envelope {jsonrpc:"2.0", method, params:{...}}. The
 * caller fills params; ownership transfers on send_event_to_subscribers. */
static cJSON *new_event_envelope(const char *method) {
	cJSON *e = cJSON_CreateObject();
	cJSON_AddStringToObject(e, "jsonrpc", "2.0");
	cJSON_AddStringToObject(e, "method", method);
	return e;
}

/* Vbord (FS rising edge) chained delegate. Calls the original (coco3's
 * gime_fs) first so all existing logic runs, then broadcasts a vbord
 * event to subscribed clients. Single-instance: assumes one
 * monitor_interface per process; the file-static reference is fetched
 * from the delegate sptr we set during interface_new. */
void monitor_fs_chain_handler(void *sptr, _Bool level) {
	struct monitor_interface_private *mip = sptr;
	if (mip->fs_chain.prev_func) {
		mip->fs_chain.prev_func(mip->fs_chain.prev_sptr, level);
	}
	if (level) {  /* rising edge = entering vertical border */
		cJSON *evt = new_event_envelope("vbord");
		cJSON *p = cJSON_CreateObject();
		cJSON_AddItemToObject(evt, "params", p);
		send_event_to_subscribers(mip, MONITOR_EV_VBORD, evt);
	}
}

/* M5: shared BP-table teardown helper. Also drops M6a watchpoints. Caller
 * must hold run_state_mt. */
static void monitor_bps_clear_locked(struct monitor_interface_private *mip) {
	if (!mip->bps) return;
	for (struct monitor_bp *b = mip->bps_head; b; ) {
		bp_hbreak_remove(mip->bps, b->addr);
		struct monitor_bp *next = b->next;
		free(b);
		b = next;
	}
	mip->bps_head = NULL;
	for (struct monitor_wp *w = mip->wps_head; w; ) {
		bp_wp_remove_range(mip->bps, w->type, w->addr_lo, w->addr_hi);
		struct monitor_wp *next = w->next;
		free(w);
		w = next;
	}
	mip->wps_head = NULL;
}

/* M5: best-effort goodbye notification on a still-open connection. Used
 * during shutdown; failure is silently ignored since we're tearing down. */
static void send_goodbye_best_effort(int fd, pthread_mutex_t *write_mt) {
	if (fd < 0) return;
	cJSON *evt = cJSON_CreateObject();
	cJSON_AddStringToObject(evt, "jsonrpc", "2.0");
	cJSON_AddStringToObject(evt, "method", "goodbye");
	cJSON *p = cJSON_CreateObject();
	cJSON_AddStringToObject(p, "reason", "shutdown");
	cJSON_AddItemToObject(evt, "params", p);
	(void)send_json(fd, write_mt,evt);
}

void monitor_interface_free(struct monitor_interface *mi) {
	struct monitor_interface_private *mip = (struct monitor_interface_private *)mi;
	if (!mip) return;

	/* M6a multi-client shutdown:
	 * 1. Set shutting_down flag and broadcast goodbye to all connected
	 *    clients while their write_mt is still valid.
	 * 2. shutdown(SHUT_RDWR) each client fd to break any blocked read_line.
	 * 3. pthread_cancel + join all worker threads EXCEPT self (the quit
	 *    method path: exit→atexit→here is invoked from inside a worker;
	 *    that thread will return naturally after this function returns).
	 * 4. Cancel + join the accept thread (also except self).
	 */
	pthread_t self = pthread_self();
	pthread_mutex_lock(&mip->clients_mt);
	mip->shutting_down = 1;
	struct monitor_client *c, *cn;
	for (c = mip->clients_head; c; c = c->next) {
		send_goodbye_best_effort(c->fd, &c->write_mt);
		if (c->fd >= 0) shutdown(c->fd, SHUT_RDWR);
	}
	pthread_mutex_unlock(&mip->clients_mt);

	/* Take down workers (skip self). */
	pthread_mutex_lock(&mip->clients_mt);
	for (c = mip->clients_head; c; c = c->next) {
		if (!pthread_equal(self, c->tid)) {
			pthread_cancel(c->tid);
		}
	}
	pthread_mutex_unlock(&mip->clients_mt);
	/* Detached workers will free themselves; we don't join here. The
	 * shutdown(SHUT_RDWR) + cancel ensures they reach unregister quickly. */

	/* Accept thread teardown — skip if called from inside it (it isn't, in
	 * any current path, since we moved away from inline handle_connection,
	 * but the guard is cheap). */
	if (!pthread_equal(self, mip->sock_thread)) {
		pthread_cancel(mip->sock_thread);
		pthread_join(mip->sock_thread, NULL);
	}

	if (mip->listenfd >= 0) close(mip->listenfd);
	if (mip->info) freeaddrinfo(mip->info);

	/* Wake any emu thread waiter so machine teardown can proceed. */
	pthread_mutex_lock(&mip->run_state_mt);
	mip->run_state = monitor_run_state_running;
	pthread_cond_broadcast(&mip->run_state_cv);
	monitor_bps_clear_locked(mip);
	pthread_mutex_unlock(&mip->run_state_mt);

	/* Restore the chained signal_fs delegate if we replaced it. */
	if (mip->fs_chain.installed && mip->gime) {
		mip->gime->signal_fs.func = mip->fs_chain.prev_func;
		mip->gime->signal_fs.sptr = mip->fs_chain.prev_sptr;
	}

	pthread_mutex_destroy(&mip->run_state_mt);
	pthread_cond_destroy(&mip->run_state_cv);
	pthread_mutex_destroy(&mip->clients_mt);
	pthread_cond_destroy(&mip->clients_done_cv);
	free(mip->bound_host);
	free(mip->bound_port);
	free(mip);
	(void)cn;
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

/* M4: called by coco3_run while monitor_run_lock is held. If a step is
 * pending, decrements the counter and returns 1, telling the caller to
 * single-step instead of full-run. */
int monitor_run_take_step(struct monitor_interface *mi) {
	struct monitor_interface_private *mip = (struct monitor_interface_private *)mi;
	if (mip->step_pending > 0) {
		mip->step_pending--;
		return 1;
	}
	return 0;
}

/* M4: called by coco3_run with run_state_mt held (via run_lock). Records the
 * stop reason and PC, transitions to halted, wakes wait_for_stop.
 * M6a: also broadcasts a 'bp' event to subscribers when a breakpoint fires. */
void monitor_mark_stopped(struct monitor_interface *mi, int reason, unsigned pc) {
	struct monitor_interface_private *mip = (struct monitor_interface_private *)mi;
	mip->run_state = monitor_run_state_halted;
	mip->last_stop = (enum monitor_stop_reason)reason;
	mip->last_stop_pc = (uint16_t)pc;
	mip->last_stop_bp_id = 0;
	unsigned bpid = 0;
	if (reason == MONITOR_STOP_BREAKPOINT) {
		for (struct monitor_bp *b = mip->bps_head; b; b = b->next) {
			if (b->addr == (uint16_t)pc) {
				mip->last_stop_bp_id = b->id;
				bpid = b->id;
				break;
			}
		}
	}
	pthread_cond_broadcast(&mip->run_state_cv);

	/* Broadcast bp event AFTER waking wait_for_stop so a client that uses
	 * both consumers gets the event regardless of which one it reads first.
	 * Note: we hold run_state_mt here. send_event_to_subscribers takes a
	 * different mutex (clients_mt) so no inversion risk. */
	if (reason == MONITOR_STOP_BREAKPOINT) {
		cJSON *evt = new_event_envelope("bp");
		cJSON *p = cJSON_CreateObject();
		cJSON_AddNumberToObject(p, "pc", pc);
		if (bpid) cJSON_AddNumberToObject(p, "bp_id", bpid);
		cJSON_AddItemToObject(evt, "params", p);
		send_event_to_subscribers(mip, MONITOR_EV_BP, evt);
	}
}

/* Called from the socket thread to flip the gate. */
static void monitor_set_state(struct monitor_interface_private *mip,
                              enum monitor_run_state st) {
	pthread_mutex_lock(&mip->run_state_mt);
	mip->run_state = st;
	if (st == monitor_run_state_running) {
		/* On run, clear last-stop so wait_for_stop only returns *next* events. */
		mip->last_stop = MONITOR_STOP_NONE;
	} else if (st == monitor_run_state_halted) {
		/* External pause command. */
		mip->last_stop = MONITOR_STOP_PAUSE;
		mip->last_stop_pc = mip->cpu ? mip->cpu->reg_pc : 0;
		mip->last_stop_bp_id = 0;
	}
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
static int send_json(int fd, pthread_mutex_t *write_mt, cJSON *obj) {
	char *s = cJSON_PrintUnformatted(obj);
	cJSON_Delete(obj);
	if (!s) return -1;
	size_t len = strlen(s);
	int rc = 0;
	if (write_mt) pthread_mutex_lock(write_mt);
	if (write(fd, s, len) != (ssize_t)len) rc = -1;
	else if (write(fd, "\n", 1) != 1) rc = -1;
	if (write_mt) pthread_mutex_unlock(write_mt);
	free(s);
	return rc;
}

/* read_line return codes */
#define RL_EOF       (-1)
#define RL_OVERFLOW  (-2)
#define RL_IOERR     (-3)
/* Sized to hold a write_memory request with the full 64 KB payload encoded as
 * hex (128 KB) plus JSON envelope. */
#define MONITOR_LINE_MAX (192 * 1024)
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
/* M2 helpers — memory + register access                                    */
/* ----------------------------------------------------------------------- */

/* Maximum bytes per read_memory / write_memory request (plan §Failure modes). */
#define MONITOR_RW_MAX_BYTES (64 * 1024)

static int hex_nibble(char c) {
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return 10 + c - 'a';
	if (c >= 'A' && c <= 'F') return 10 + c - 'A';
	return -1;
}

/* Decode a hex string into a freshly-malloc'd byte buffer. Returns 0 on
 * success and writes *out / *out_len; -1 on bad chars or odd length. */
static int parse_hex_string(const char *s, uint8_t **out, size_t *out_len) {
	size_t slen = strlen(s);
	if (slen & 1) return -1;
	size_t n = slen / 2;
	uint8_t *buf = xmalloc(n ? n : 1);
	for (size_t i = 0; i < n; ++i) {
		int hi = hex_nibble(s[i * 2]);
		int lo = hex_nibble(s[i * 2 + 1]);
		if (hi < 0 || lo < 0) { free(buf); return -1; }
		buf[i] = (uint8_t)((hi << 4) | lo);
	}
	*out = buf;
	*out_len = n;
	return 0;
}

/* Encode bytes as a lowercase hex string. Caller frees. */
static char *to_hex_string(const uint8_t *bytes, size_t n) {
	static const char digits[] = "0123456789abcdef";
	char *s = xmalloc(n * 2 + 1);
	for (size_t i = 0; i < n; ++i) {
		s[i * 2]     = digits[bytes[i] >> 4];
		s[i * 2 + 1] = digits[bytes[i] & 0xF];
	}
	s[n * 2] = 0;
	return s;
}

static cJSON *make_target_running_error(void) {
	return make_error(-32001, "target_running");
}

/* Read an integer field that the client may pass as a JSON number or as a
 * hex string ("0xFE00" / "FE00"). Returns 0 on success. */
static int get_int_field(cJSON *obj, const char *name, long *out) {
	cJSON *v = cJSON_GetObjectItem(obj, name);
	if (!v) return -1;
	if (cJSON_IsNumber(v)) {
		*out = (long)v->valuedouble;
		return 0;
	}
	if (cJSON_IsString(v)) {
		const char *s = v->valuestring;
		if (!s) return -1;
		int base = 10;
		if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { s += 2; base = 16; }
		char *end = NULL;
		long val = strtol(s, &end, base);
		if (!end || *end != 0) return -1;
		*out = val;
		return 0;
	}
	return -1;
}

/* ----------------------------------------------------------------------- */
/* Per-connection handler                                                  */
/* ----------------------------------------------------------------------- */

static void send_hello(struct monitor_client *cl) {
	struct monitor_interface_private *mip = cl->mip;
	int fd = cl->fd;
	pthread_mutex_t *write_mt = &cl->write_mt;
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
	(void)send_json(fd, write_mt, root);
}

/* Dispatch a single request object. Returns 0 on normal handling, -1 if the
 * connection should be torn down. */
static int dispatch_request(struct monitor_client *cl, cJSON *req) {
	int fd = cl->fd;
	pthread_mutex_t *write_mt = &cl->write_mt;
	struct monitor_interface_private *mip = cl->mip;
	cJSON *id = cJSON_GetObjectItem(req, "id");
	cJSON *jsonrpc = cJSON_GetObjectItem(req, "jsonrpc");
	cJSON *method = cJSON_GetObjectItem(req, "method");

	if (!cJSON_IsString(jsonrpc) || strcmp(jsonrpc->valuestring, "2.0") != 0
	    || !cJSON_IsString(method)) {
		cJSON *env = make_reply_envelope(id);
		cJSON_AddItemToObject(env, "error", make_error(-32600, "invalid request"));
		return send_json(fd, write_mt,env);
	}

	const char *m = method->valuestring;

	if (strcmp(m, "get_run_state") == 0) {
		pthread_mutex_lock(&mip->run_state_mt);
		_Bool halted = mip->run_state == monitor_run_state_halted;
		enum monitor_stop_reason r = mip->last_stop;
		uint16_t pc = mip->last_stop_pc;
		unsigned bpid = mip->last_stop_bp_id;
		pthread_mutex_unlock(&mip->run_state_mt);
		cJSON *env = make_reply_envelope(id);
		cJSON *result = cJSON_CreateObject();
		cJSON_AddStringToObject(result, "state", halted ? "halted" : "running");
		if (halted && r != MONITOR_STOP_NONE) {
			const char *rn = "pause";
			if (r == MONITOR_STOP_BREAKPOINT) rn = "breakpoint";
			else if (r == MONITOR_STOP_STEP) rn = "step";
			cJSON_AddStringToObject(result, "last_stop_reason", rn);
			cJSON_AddNumberToObject(result, "last_stop_pc", pc);
			if (bpid) cJSON_AddNumberToObject(result, "last_stop_bp_id", bpid);
		}
		cJSON_AddItemToObject(env, "result", result);
		return send_json(fd, write_mt,env);
	}

	if (strcmp(m, "run") == 0) {
		monitor_set_state(mip, monitor_run_state_running);
		cJSON *env = make_reply_envelope(id);
		cJSON *result = cJSON_CreateObject();
		cJSON_AddBoolToObject(result, "ok", 1);
		cJSON_AddItemToObject(env, "result", result);
		return send_json(fd, write_mt,env);
	}

	if (strcmp(m, "pause") == 0) {
		monitor_set_state(mip, monitor_run_state_halted);
		cJSON *env = make_reply_envelope(id);
		cJSON *result = cJSON_CreateObject();
		cJSON_AddBoolToObject(result, "ok", 1);
		cJSON_AddItemToObject(env, "result", result);
		return send_json(fd, write_mt,env);
	}

	/* ----- M2: memory + register access ------------------------------- */

	cJSON *params = cJSON_GetObjectItem(req, "params");

	if (strcmp(m, "read_memory") == 0) {
		if (!cJSON_IsObject(params)) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32602, "missing params"));
			return send_json(fd, write_mt,env);
		}
		long addr_l = 0, len_l = 0;
		if (get_int_field(params, "addr", &addr_l) < 0
		    || get_int_field(params, "length", &len_l) < 0
		    || addr_l < 0
		    || len_l < 0 || len_l > MONITOR_RW_MAX_BYTES) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32602,
			        "invalid addr/length (0 <= length <= 65536)"));
			return send_json(fd, write_mt,env);
		}
		cJSON *space = cJSON_GetObjectItem(params, "space");
		const char *space_s = (space && cJSON_IsString(space)) ? space->valuestring : "cpu";
		size_t len = (size_t)len_l;
		uint8_t *buf = xmalloc(len ? len : 1);

		if (strcmp(space_s, "cpu") == 0) {
			if (addr_l > 0xFFFF) {
				free(buf);
				cJSON *env = make_reply_envelope(id);
				cJSON_AddItemToObject(env, "error", make_error(-32602,
				        "cpu-space addr must be 0..0xFFFF"));
				return send_json(fd, write_mt,env);
			}
			uint16_t A = (uint16_t)addr_l;
			for (size_t i = 0; i < len; ++i) {
				buf[i] = mip->machine->read_byte(mip->machine, A++, 0);
			}
		} else if (strcmp(space_s, "physical") == 0) {
			if (!mip->ram || !mip->ram->d) {
				free(buf);
				cJSON *env = make_reply_envelope(id);
				cJSON_AddItemToObject(env, "error", make_error(-32603, "no RAM attached"));
				return send_json(fd, write_mt,env);
			}
			size_t bank_size = mip->ram->bank_nelems;
			size_t total = (size_t)mip->ram->nbanks * bank_size;
			if ((size_t)addr_l >= total || (size_t)addr_l + len > total) {
				free(buf);
				cJSON *env = make_reply_envelope(id);
				cJSON_AddItemToObject(env, "error", make_error(-32602,
				        "physical addr out of range"));
				return send_json(fd, write_mt,env);
			}
			for (size_t i = 0; i < len; ++i) {
				size_t p = (size_t)addr_l + i;
				unsigned bank = p / bank_size;
				size_t off = p % bank_size;
				uint8_t *bp = (uint8_t *)mip->ram->d[bank];
				buf[i] = bp ? bp[off] : 0xFF;
			}
		} else {
			free(buf);
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32602,
			        "space must be 'cpu' or 'physical'"));
			return send_json(fd, write_mt,env);
		}

		char *hex = to_hex_string(buf, len);
		free(buf);
		cJSON *env = make_reply_envelope(id);
		cJSON *result = cJSON_CreateObject();
		cJSON_AddStringToObject(result, "space", space_s);
		cJSON_AddNumberToObject(result, "addr", (double)addr_l);
		cJSON_AddNumberToObject(result, "length", (double)len);
		cJSON_AddStringToObject(result, "data", hex);
		cJSON_AddItemToObject(env, "result", result);
		free(hex);
		return send_json(fd, write_mt,env);
	}

	if (strcmp(m, "write_memory") == 0) {
		if (monitor_get_state(mip) != monitor_run_state_halted) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_target_running_error());
			return send_json(fd, write_mt,env);
		}
		if (!cJSON_IsObject(params)) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32602, "missing params"));
			return send_json(fd, write_mt,env);
		}
		long addr_l = 0;
		if (get_int_field(params, "addr", &addr_l) < 0 || addr_l < 0) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32602, "invalid addr"));
			return send_json(fd, write_mt,env);
		}
		cJSON *space = cJSON_GetObjectItem(params, "space");
		const char *space_s = (space && cJSON_IsString(space)) ? space->valuestring : "cpu";
		cJSON *data = cJSON_GetObjectItem(params, "data");
		if (!data || !cJSON_IsString(data) || !data->valuestring) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32602, "missing data hex string"));
			return send_json(fd, write_mt,env);
		}
		uint8_t *bytes = NULL;
		size_t nbytes = 0;
		if (parse_hex_string(data->valuestring, &bytes, &nbytes) < 0) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32602, "invalid data hex string"));
			return send_json(fd, write_mt,env);
		}
		if (nbytes > MONITOR_RW_MAX_BYTES) {
			free(bytes);
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32602,
			        "data exceeds 64 KB"));
			return send_json(fd, write_mt,env);
		}

		if (strcmp(space_s, "cpu") == 0) {
			if (addr_l > 0xFFFF || (addr_l + (long)nbytes) > 0x10000) {
				free(bytes);
				cJSON *env = make_reply_envelope(id);
				cJSON_AddItemToObject(env, "error", make_error(-32602,
				        "cpu-space write out of range or wraps past 0xFFFF"));
				return send_json(fd, write_mt,env);
			}
			uint16_t A = (uint16_t)addr_l;
			for (size_t i = 0; i < nbytes; ++i) {
				mip->machine->write_byte(mip->machine, A++, bytes[i]);
			}
		} else if (strcmp(space_s, "physical") == 0) {
			if (!mip->ram || !mip->ram->d) {
				free(bytes);
				cJSON *env = make_reply_envelope(id);
				cJSON_AddItemToObject(env, "error", make_error(-32603, "no RAM attached"));
				return send_json(fd, write_mt,env);
			}
			size_t bank_size = mip->ram->bank_nelems;
			size_t total = (size_t)mip->ram->nbanks * bank_size;
			if ((size_t)addr_l >= total || (size_t)addr_l + nbytes > total) {
				free(bytes);
				cJSON *env = make_reply_envelope(id);
				cJSON_AddItemToObject(env, "error", make_error(-32602,
				        "physical addr out of range"));
				return send_json(fd, write_mt,env);
			}
			for (size_t i = 0; i < nbytes; ++i) {
				size_t p = (size_t)addr_l + i;
				unsigned bank = p / bank_size;
				size_t off = p % bank_size;
				uint8_t *bp = (uint8_t *)mip->ram->d[bank];
				if (bp) bp[off] = bytes[i];
			}
		} else {
			free(bytes);
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32602,
			        "space must be 'cpu' or 'physical'"));
			return send_json(fd, write_mt,env);
		}

		free(bytes);
		cJSON *env = make_reply_envelope(id);
		cJSON *result = cJSON_CreateObject();
		cJSON_AddBoolToObject(result, "ok", 1);
		cJSON_AddNumberToObject(result, "written", (double)nbytes);
		cJSON_AddStringToObject(result, "space", space_s);
		cJSON_AddItemToObject(env, "result", result);
		return send_json(fd, write_mt,env);
	}

	if (strcmp(m, "read_registers") == 0) {
		struct MC6809 *cpu = mip->cpu;
		cJSON *env = make_reply_envelope(id);
		cJSON *r = cJSON_CreateObject();
		uint8_t a = MC6809_REG_A(cpu);
		uint8_t b = MC6809_REG_B(cpu);
		cJSON_AddNumberToObject(r, "a",  a);
		cJSON_AddNumberToObject(r, "b",  b);
		cJSON_AddNumberToObject(r, "d",  (a << 8) | b);
		cJSON_AddNumberToObject(r, "cc", cpu->reg_cc);
		cJSON_AddNumberToObject(r, "dp", cpu->reg_dp);
		cJSON_AddNumberToObject(r, "x",  cpu->reg_x);
		cJSON_AddNumberToObject(r, "y",  cpu->reg_y);
		cJSON_AddNumberToObject(r, "u",  cpu->reg_u);
		cJSON_AddNumberToObject(r, "s",  cpu->reg_s);
		cJSON_AddNumberToObject(r, "pc", cpu->reg_pc);
		cJSON_AddItemToObject(env, "result", r);
		return send_json(fd, write_mt,env);
	}

	if (strcmp(m, "write_registers") == 0) {
		if (monitor_get_state(mip) != monitor_run_state_halted) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_target_running_error());
			return send_json(fd, write_mt,env);
		}
		if (!cJSON_IsObject(params)) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32602, "missing params"));
			return send_json(fd, write_mt,env);
		}
		struct MC6809 *cpu = mip->cpu;
		long v;
		/* 8-bit: a, b, cc, dp. Range check 0..0xFF. */
		const struct { const char *name; int width; } fields8[] = {
			{ "a", 8 }, { "b", 8 }, { "cc", 8 }, { "dp", 8 }, { NULL, 0 }
		};
		const struct { const char *name; int width; } fields16[] = {
			{ "x", 16 }, { "y", 16 }, { "u", 16 }, { "s", 16 }, { "pc", 16 }, { NULL, 0 }
		};
		for (int i = 0; fields8[i].name; ++i) {
			if (!cJSON_GetObjectItem(params, fields8[i].name)) continue;
			if (get_int_field(params, fields8[i].name, &v) < 0
			    || v < 0 || v > 0xFF) {
				cJSON *env = make_reply_envelope(id);
				char msg[64];
				snprintf(msg, sizeof(msg), "invalid value for register '%s' (8-bit)", fields8[i].name);
				cJSON_AddItemToObject(env, "error", make_error(-32602, msg));
				return send_json(fd, write_mt,env);
			}
		}
		for (int i = 0; fields16[i].name; ++i) {
			if (!cJSON_GetObjectItem(params, fields16[i].name)) continue;
			if (get_int_field(params, fields16[i].name, &v) < 0
			    || v < 0 || v > 0xFFFF) {
				cJSON *env = make_reply_envelope(id);
				char msg[64];
				snprintf(msg, sizeof(msg), "invalid value for register '%s' (16-bit)", fields16[i].name);
				cJSON_AddItemToObject(env, "error", make_error(-32602, msg));
				return send_json(fd, write_mt,env);
			}
		}
		/* All validated — apply. Ignore unrecognised fields silently per
		 * Postel; flag obviously bogus ones above. */
		if (get_int_field(params, "a",  &v) == 0) MC6809_REG_A(cpu) = (uint8_t)v;
		if (get_int_field(params, "b",  &v) == 0) MC6809_REG_B(cpu) = (uint8_t)v;
		if (get_int_field(params, "cc", &v) == 0) cpu->reg_cc = (uint8_t)v;
		if (get_int_field(params, "dp", &v) == 0) cpu->reg_dp = (uint8_t)v;
		if (get_int_field(params, "x",  &v) == 0) cpu->reg_x = (uint16_t)v;
		if (get_int_field(params, "y",  &v) == 0) cpu->reg_y = (uint16_t)v;
		if (get_int_field(params, "u",  &v) == 0) cpu->reg_u = (uint16_t)v;
		if (get_int_field(params, "s",  &v) == 0) cpu->reg_s = (uint16_t)v;
		if (get_int_field(params, "pc", &v) == 0) cpu->reg_pc = (uint16_t)v;
		/* "d" not accepted on write — it's derived from a/b. */
		cJSON *env = make_reply_envelope(id);
		cJSON *result = cJSON_CreateObject();
		cJSON_AddBoolToObject(result, "ok", 1);
		cJSON_AddItemToObject(env, "result", result);
		return send_json(fd, write_mt,env);
	}

	/* ----- M5: lifecycle (reset, attach, detach) --------------------- */

	if (strcmp(m, "attach") == 0) {
		/* Lightweight ceremony: re-publish the hello-shaped state to the
		 * caller. Idempotent; allowed running or halted. */
		cJSON *env = make_reply_envelope(id);
		cJSON *r = cJSON_CreateObject();
		cJSON_AddStringToObject(r, "monitor_protocol_version", MONITOR_PROTOCOL_VERSION);
		cJSON_AddStringToObject(r, "xroar_version", PACKAGE_VERSION);
		cJSON_AddStringToObject(r, "machine_name", "coco3");
		cJSON_AddStringToObject(r, "run_state",
		                        monitor_get_state(mip) == monitor_run_state_halted
		                            ? "halted" : "running");
		cJSON_AddItemToObject(env, "result", r);
		return send_json(fd, write_mt,env);
	}

	if (strcmp(m, "detach") == 0) {
		/* Reply ok, then signal the connection loop to tear down. CPU
		 * state is preserved across detach per plan §Lifecycle
		 * "Last client disconnects while halted ... CPU stays halted". */
		cJSON *env = make_reply_envelope(id);
		cJSON *r = cJSON_CreateObject();
		cJSON_AddBoolToObject(r, "ok", 1);
		cJSON_AddItemToObject(env, "result", r);
		(void)send_json(fd, write_mt,env);
		return -1; /* causes handle_connection to break and close the fd */
	}

	if (strcmp(m, "quit") == 0) {
		/* M5: graceful XRoar shutdown. Reply first, then trigger exit()
		 * which runs the atexit chain → xroar_shutdown → part_free →
		 * coco3_free → monitor_interface_free → goodbye. */
		cJSON *env = make_reply_envelope(id);
		cJSON *r = cJSON_CreateObject();
		cJSON_AddBoolToObject(r, "ok", 1);
		cJSON_AddItemToObject(env, "result", r);
		(void)send_json(fd, write_mt,env);
		exit(0); /* unreachable past here */
	}

	if (strcmp(m, "reset") == 0) {
		if (monitor_get_state(mip) != monitor_run_state_halted) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_target_running_error());
			return send_json(fd, write_mt,env);
		}
		cJSON *kind = cJSON_IsObject(params) ? cJSON_GetObjectItem(params, "kind") : NULL;
		const char *kind_s = (kind && cJSON_IsString(kind)) ? kind->valuestring : "soft";
		int hard;
		if (strcmp(kind_s, "soft") == 0) hard = 0;
		else if (strcmp(kind_s, "hard") == 0) hard = 1;
		else {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32602, "kind must be 'soft' or 'hard'"));
			return send_json(fd, write_mt,env);
		}
		/* Clear BPs first under the lock so a concurrent BP fire can't
		 * race with reset. The CPU is halted, so machine->reset is
		 * safe to invoke from this thread. */
		pthread_mutex_lock(&mip->run_state_mt);
		monitor_bps_clear_locked(mip);
		mip->last_stop = MONITOR_STOP_NONE;
		pthread_mutex_unlock(&mip->run_state_mt);
		mip->machine->reset(mip->machine, hard);

		cJSON *env = make_reply_envelope(id);
		cJSON *result = cJSON_CreateObject();
		cJSON_AddBoolToObject(result, "ok", 1);
		cJSON_AddStringToObject(result, "kind", kind_s);
		cJSON_AddItemToObject(env, "result", result);
		int rc = send_json(fd, write_mt, env);

		/* M6a: broadcast 'reset' event to all subscribed clients (not just
		 * the requester). */
		cJSON *evt = new_event_envelope("reset");
		cJSON *p = cJSON_CreateObject();
		cJSON_AddStringToObject(p, "kind", kind_s);
		cJSON_AddItemToObject(evt, "params", p);
		send_event_to_subscribers(mip, MONITOR_EV_RESET, evt);
		return rc;
	}

	/* ----- M4: breakpoints + step + wait_for_stop --------------------- */

	if (strcmp(m, "set_breakpoint") == 0) {
		if (!mip->bps) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32603, "no bp_session"));
			return send_json(fd, write_mt,env);
		}
		if (monitor_get_state(mip) != monitor_run_state_halted) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_target_running_error());
			return send_json(fd, write_mt,env);
		}
		if (!cJSON_IsObject(params)) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32602, "missing params"));
			return send_json(fd, write_mt,env);
		}
		long addr_l = 0;
		if (get_int_field(params, "addr", &addr_l) < 0 || addr_l < 0 || addr_l > 0xFFFF) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32602, "invalid addr"));
			return send_json(fd, write_mt,env);
		}
		cJSON *kind = cJSON_GetObjectItem(params, "kind");
		const char *kind_s = (kind && cJSON_IsString(kind)) ? kind->valuestring : "exec";
		if (strcmp(kind_s, "exec") != 0) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32602,
			        "M4 supports kind='exec' only (watchpoints in M6)"));
			return send_json(fd, write_mt,env);
		}
		pthread_mutex_lock(&mip->run_state_mt);
		struct monitor_bp *b = xmalloc(sizeof(*b));
		b->id = mip->next_bp_id++;
		b->addr = (uint16_t)addr_l;
		b->next = mip->bps_head;
		mip->bps_head = b;
		bp_hbreak_add(mip->bps, b->addr);
		unsigned new_id = b->id;
		pthread_mutex_unlock(&mip->run_state_mt);
		cJSON *env = make_reply_envelope(id);
		cJSON *result = cJSON_CreateObject();
		cJSON_AddNumberToObject(result, "id", (double)new_id);
		cJSON_AddNumberToObject(result, "addr", (double)addr_l);
		cJSON_AddStringToObject(result, "kind", "exec");
		cJSON_AddItemToObject(env, "result", result);
		return send_json(fd, write_mt,env);
	}

	if (strcmp(m, "clear_breakpoint") == 0) {
		if (monitor_get_state(mip) != monitor_run_state_halted) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_target_running_error());
			return send_json(fd, write_mt,env);
		}
		if (!cJSON_IsObject(params)) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32602, "missing params"));
			return send_json(fd, write_mt,env);
		}
		long want_id = 0;
		if (get_int_field(params, "id", &want_id) < 0 || want_id < 1) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32602, "invalid id"));
			return send_json(fd, write_mt,env);
		}
		pthread_mutex_lock(&mip->run_state_mt);
		struct monitor_bp **pp = &mip->bps_head;
		struct monitor_bp *found = NULL;
		while (*pp) {
			if ((*pp)->id == (unsigned)want_id) {
				found = *pp;
				*pp = found->next;
				break;
			}
			pp = &(*pp)->next;
		}
		if (found && mip->bps) bp_hbreak_remove(mip->bps, found->addr);
		pthread_mutex_unlock(&mip->run_state_mt);
		if (!found) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32602, "id not found"));
			return send_json(fd, write_mt,env);
		}
		uint16_t addr = found->addr;
		free(found);
		cJSON *env = make_reply_envelope(id);
		cJSON *result = cJSON_CreateObject();
		cJSON_AddBoolToObject(result, "ok", 1);
		cJSON_AddNumberToObject(result, "addr", (double)addr);
		cJSON_AddItemToObject(env, "result", result);
		return send_json(fd, write_mt,env);
	}

	if (strcmp(m, "list_breakpoints") == 0) {
		pthread_mutex_lock(&mip->run_state_mt);
		cJSON *arr = cJSON_CreateArray();
		for (struct monitor_bp *b = mip->bps_head; b; b = b->next) {
			cJSON *o = cJSON_CreateObject();
			cJSON_AddNumberToObject(o, "id", (double)b->id);
			cJSON_AddNumberToObject(o, "addr", (double)b->addr);
			cJSON_AddStringToObject(o, "kind", "exec");
			cJSON_AddItemToArray(arr, o);
		}
		pthread_mutex_unlock(&mip->run_state_mt);
		cJSON *env = make_reply_envelope(id);
		cJSON *result = cJSON_CreateObject();
		cJSON_AddItemToObject(result, "breakpoints", arr);
		cJSON_AddItemToObject(env, "result", result);
		return send_json(fd, write_mt,env);
	}

	if (strcmp(m, "step_instruction") == 0) {
		if (monitor_get_state(mip) != monitor_run_state_halted) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_target_running_error());
			return send_json(fd, write_mt,env);
		}
		long n_l = 1;
		if (cJSON_IsObject(params)) {
			if (cJSON_GetObjectItem(params, "n")
			    && (get_int_field(params, "n", &n_l) < 0 || n_l < 1 || n_l > 1000000)) {
				cJSON *env = make_reply_envelope(id);
				cJSON_AddItemToObject(env, "error", make_error(-32602,
				        "n must be 1..1000000"));
				return send_json(fd, write_mt,env);
			}
		}
		pthread_mutex_lock(&mip->run_state_mt);
		mip->step_pending = (int)n_l;
		mip->run_state = monitor_run_state_running;
		mip->last_stop = MONITOR_STOP_NONE;
		pthread_cond_broadcast(&mip->run_state_cv);
		pthread_mutex_unlock(&mip->run_state_mt);
		cJSON *env = make_reply_envelope(id);
		cJSON *result = cJSON_CreateObject();
		cJSON_AddBoolToObject(result, "ok", 1);
		cJSON_AddNumberToObject(result, "n", (double)n_l);
		cJSON_AddItemToObject(env, "result", result);
		return send_json(fd, write_mt,env);
	}

	if (strcmp(m, "wait_for_stop") == 0) {
		long timeout_ms = 5000;
		if (cJSON_IsObject(params) && cJSON_GetObjectItem(params, "timeout_ms")) {
			if (get_int_field(params, "timeout_ms", &timeout_ms) < 0 || timeout_ms < 0) {
				cJSON *env = make_reply_envelope(id);
				cJSON_AddItemToObject(env, "error", make_error(-32602, "invalid timeout_ms"));
				return send_json(fd, write_mt,env);
			}
		}
		pthread_mutex_lock(&mip->run_state_mt);
		int timed_out = 0;
		if (mip->last_stop == MONITOR_STOP_NONE) {
			struct timeval tv;
			gettimeofday(&tv, NULL);
			tv.tv_usec += (timeout_ms % 1000) * 1000;
			tv.tv_sec  += timeout_ms / 1000 + tv.tv_usec / 1000000;
			tv.tv_usec %= 1000000;
			struct timespec ts = { tv.tv_sec, tv.tv_usec * 1000 };
			while (mip->last_stop == MONITOR_STOP_NONE) {
				int rc = pthread_cond_timedwait(&mip->run_state_cv, &mip->run_state_mt, &ts);
				if (rc == ETIMEDOUT) { timed_out = 1; break; }
			}
		}
		enum monitor_stop_reason r = mip->last_stop;
		uint16_t pc = mip->last_stop_pc;
		unsigned bpid = mip->last_stop_bp_id;
		pthread_mutex_unlock(&mip->run_state_mt);
		cJSON *env = make_reply_envelope(id);
		cJSON *result = cJSON_CreateObject();
		if (timed_out || r == MONITOR_STOP_NONE) {
			cJSON_AddStringToObject(result, "reason", "timeout");
		} else {
			const char *rn = "pause";
			if (r == MONITOR_STOP_BREAKPOINT) rn = "breakpoint";
			else if (r == MONITOR_STOP_STEP) rn = "step";
			cJSON_AddStringToObject(result, "reason", rn);
			cJSON_AddNumberToObject(result, "pc", pc);
			if (bpid) cJSON_AddNumberToObject(result, "bp_id", bpid);
		}
		cJSON_AddItemToObject(env, "result", result);
		return send_json(fd, write_mt,env);
	}

	if (strcmp(m, "read_gime_state") == 0) {
		if (!mip->gime) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32603, "no GIME on this machine"));
			return send_json(fd, write_mt,env);
		}
		struct tcc1014_monitor_view v;
		tcc1014_get_monitor_view(mip->gime, &v);

		cJSON *env = make_reply_envelope(id);
		cJSON *r = cJSON_CreateObject();

		/* Raw register shadow as an object keyed by hex address. Clients can
		 * iterate or pick specific fields; this avoids ambiguity over
		 * what offset 0..15 refers to. */
		cJSON *regs = cJSON_CreateObject();
		for (int i = 0; i < 16; ++i) {
			char key[8];
			snprintf(key, sizeof(key), "FF%02X", 0x90 + i);
			cJSON_AddNumberToObject(regs, key, v.registers[i]);
		}
		cJSON_AddItemToObject(r, "registers", regs);

		/* PARs: both tasks as flat arrays of raw 8-bit values. */
		cJSON *par0 = cJSON_CreateArray();
		cJSON *par1 = cJSON_CreateArray();
		for (int i = 0; i < 8; ++i) {
			cJSON_AddItemToArray(par0, cJSON_CreateNumber(v.mmu_bank[i]));
			cJSON_AddItemToArray(par1, cJSON_CreateNumber(v.mmu_bank[8 + i]));
		}
		cJSON *pars = cJSON_CreateObject();
		cJSON_AddItemToObject(pars, "task0", par0);
		cJSON_AddItemToObject(pars, "task1", par1);
		cJSON_AddItemToObject(r, "pars", pars);

		/* Palette: raw 6-bit values, $C0 OR explicitly stripped. */
		cJSON *pal = cJSON_CreateArray();
		for (int i = 0; i < 16; ++i) {
			cJSON_AddItemToArray(pal, cJSON_CreateNumber(v.palette_reg[i]));
		}
		cJSON_AddItemToObject(r, "palette", pal);

		cJSON_AddNumberToObject(r, "mmu_task", v.task);
		cJSON_AddBoolToObject(r, "coco", v.coco);
		cJSON_AddBoolToObject(r, "mmuen", v.mmuen);
		cJSON_AddBoolToObject(r, "mc3", v.mc3);
		cJSON_AddBoolToObject(r, "ty", v.ty);

		cJSON_AddItemToObject(env, "result", r);
		return send_json(fd, write_mt,env);
	}

	/* ----- M6a: events.subscribe, watchpoints, inject_text ----------- */

	if (strcmp(m, "events.subscribe") == 0) {
		if (!cJSON_IsObject(params)) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32602, "missing params"));
			return send_json(fd, write_mt, env);
		}
		cJSON *kinds = cJSON_GetObjectItem(params, "kinds");
		if (!cJSON_IsArray(kinds)) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32602,
			        "params.kinds must be array of strings"));
			return send_json(fd, write_mt, env);
		}
		unsigned mask = 0;
		cJSON *it;
		cJSON_ArrayForEach(it, kinds) {
			if (!cJSON_IsString(it) || !it->valuestring) {
				cJSON *env = make_reply_envelope(id);
				cJSON_AddItemToObject(env, "error", make_error(-32602,
				        "kinds entry must be string"));
				return send_json(fd, write_mt, env);
			}
			const char *k = it->valuestring;
			if      (!strcmp(k, "vbord"))         mask |= MONITOR_EV_VBORD;
			else if (!strcmp(k, "bp"))            mask |= MONITOR_EV_BP;
			else if (!strcmp(k, "reset"))         mask |= MONITOR_EV_RESET;
			else if (!strcmp(k, "state_loaded"))  mask |= MONITOR_EV_STATE_LOADED;
			else if (!strcmp(k, "machine_changed"))mask |= MONITOR_EV_MACHINE_CH;
			else {
				cJSON *env = make_reply_envelope(id);
				char msg[96];
				snprintf(msg, sizeof(msg), "unknown event kind %.40s", k);
				cJSON_AddItemToObject(env, "error", make_error(-32602, msg));
				return send_json(fd, write_mt, env);
			}
		}
		cl->sub_mask = mask;
		cJSON *env = make_reply_envelope(id);
		cJSON *result = cJSON_CreateObject();
		cJSON_AddBoolToObject(result, "ok", 1);
		cJSON_AddNumberToObject(result, "mask", mask);
		cJSON_AddNumberToObject(result, "dropped_events", cl->dropped_events);
		cJSON_AddItemToObject(env, "result", result);
		return send_json(fd, write_mt, env);
	}

	if (strcmp(m, "set_watchpoint") == 0) {
		if (!mip->bps) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32603, "no bp_session"));
			return send_json(fd, write_mt, env);
		}
		if (monitor_get_state(mip) != monitor_run_state_halted) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_target_running_error());
			return send_json(fd, write_mt, env);
		}
		if (!cJSON_IsObject(params)) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32602, "missing params"));
			return send_json(fd, write_mt, env);
		}
		long addr_l = 0, len_l = 1;
		if (get_int_field(params, "addr", &addr_l) < 0
		    || addr_l < 0 || addr_l > 0xFFFF) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32602, "invalid addr"));
			return send_json(fd, write_mt, env);
		}
		if (cJSON_GetObjectItem(params, "length")
		    && (get_int_field(params, "length", &len_l) < 0
		        || len_l < 1 || len_l > 0x10000
		        || (addr_l + len_l) > 0x10000)) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32602, "invalid length"));
			return send_json(fd, write_mt, env);
		}
		cJSON *kind = cJSON_GetObjectItem(params, "kind");
		const char *kind_s = (kind && cJSON_IsString(kind)) ? kind->valuestring : "rw";
		unsigned type;
		if      (!strcmp(kind_s, "r"))  type = BP_WP_READ;
		else if (!strcmp(kind_s, "w"))  type = BP_WP_WRITE;
		else if (!strcmp(kind_s, "rw")) type = BP_WP_ACCESS;
		else {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32602, "kind must be 'r'|'w'|'rw'"));
			return send_json(fd, write_mt, env);
		}
		pthread_mutex_lock(&mip->run_state_mt);
		struct monitor_wp *w = xmalloc(sizeof(*w));
		w->id = mip->next_wp_id++;
		w->addr_lo = (uint16_t)addr_l;
		w->addr_hi = (uint16_t)(addr_l + len_l - 1);
		w->type = type;
		w->next = mip->wps_head;
		mip->wps_head = w;
		bp_wp_add_range(mip->bps, type, w->addr_lo, w->addr_hi, mip->bps->trap_handler);
		unsigned new_id = w->id;
		pthread_mutex_unlock(&mip->run_state_mt);

		cJSON *env = make_reply_envelope(id);
		cJSON *result = cJSON_CreateObject();
		cJSON_AddNumberToObject(result, "id", new_id);
		cJSON_AddNumberToObject(result, "addr", addr_l);
		cJSON_AddNumberToObject(result, "length", len_l);
		cJSON_AddStringToObject(result, "kind", kind_s);
		cJSON_AddItemToObject(env, "result", result);
		return send_json(fd, write_mt, env);
	}

	if (strcmp(m, "clear_watchpoint") == 0) {
		if (monitor_get_state(mip) != monitor_run_state_halted) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_target_running_error());
			return send_json(fd, write_mt, env);
		}
		long want_id = 0;
		if (!cJSON_IsObject(params)
		    || get_int_field(params, "id", &want_id) < 0 || want_id < 1) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32602, "invalid id"));
			return send_json(fd, write_mt, env);
		}
		pthread_mutex_lock(&mip->run_state_mt);
		struct monitor_wp **pp = &mip->wps_head;
		struct monitor_wp *found = NULL;
		while (*pp) {
			if ((*pp)->id == (unsigned)want_id) {
				found = *pp; *pp = found->next; break;
			}
			pp = &(*pp)->next;
		}
		if (found && mip->bps) {
			bp_wp_remove_range(mip->bps, found->type, found->addr_lo, found->addr_hi);
		}
		pthread_mutex_unlock(&mip->run_state_mt);
		if (!found) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32602, "id not found"));
			return send_json(fd, write_mt, env);
		}
		free(found);
		cJSON *env = make_reply_envelope(id);
		cJSON *result = cJSON_CreateObject();
		cJSON_AddBoolToObject(result, "ok", 1);
		cJSON_AddItemToObject(env, "result", result);
		return send_json(fd, write_mt, env);
	}

	if (strcmp(m, "list_watchpoints") == 0) {
		pthread_mutex_lock(&mip->run_state_mt);
		cJSON *arr = cJSON_CreateArray();
		for (struct monitor_wp *w = mip->wps_head; w; w = w->next) {
			cJSON *o = cJSON_CreateObject();
			cJSON_AddNumberToObject(o, "id", w->id);
			cJSON_AddNumberToObject(o, "addr", w->addr_lo);
			cJSON_AddNumberToObject(o, "length", (w->addr_hi - w->addr_lo) + 1);
			const char *k = "rw";
			if (w->type == BP_WP_READ) k = "r";
			else if (w->type == BP_WP_WRITE) k = "w";
			cJSON_AddStringToObject(o, "kind", k);
			cJSON_AddItemToArray(arr, o);
		}
		pthread_mutex_unlock(&mip->run_state_mt);
		cJSON *env = make_reply_envelope(id);
		cJSON *result = cJSON_CreateObject();
		cJSON_AddItemToObject(result, "watchpoints", arr);
		cJSON_AddItemToObject(env, "result", result);
		return send_json(fd, write_mt, env);
	}

	if (strcmp(m, "inject_text") == 0) {
		if (!xroar.auto_kbd) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32603,
			        "no auto_kbd on this machine"));
			return send_json(fd, write_mt, env);
		}
		if (!cJSON_IsObject(params)) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32602, "missing params"));
			return send_json(fd, write_mt, env);
		}
		cJSON *text = cJSON_GetObjectItem(params, "text");
		if (!cJSON_IsString(text) || !text->valuestring) {
			cJSON *env = make_reply_envelope(id);
			cJSON_AddItemToObject(env, "error", make_error(-32602,
			        "params.text must be string"));
			return send_json(fd, write_mt, env);
		}
		size_t len = strlen(text->valuestring);
		/* ak_parse_type_string honors escape sequences like \\r for carriage
		 * return (matches the -type CLI option semantics) — convenient for
		 * scripted boot sequences. ak_type_string_len takes raw bytes. */
		cJSON *escapes = cJSON_GetObjectItem(params, "parse_escapes");
		if (escapes && cJSON_IsBool(escapes) && cJSON_IsTrue(escapes)) {
			ak_parse_type_string(xroar.auto_kbd, text->valuestring);
		} else {
			ak_type_string_len(xroar.auto_kbd, text->valuestring, len);
		}
		cJSON *env = make_reply_envelope(id);
		cJSON *result = cJSON_CreateObject();
		cJSON_AddBoolToObject(result, "ok", 1);
		cJSON_AddNumberToObject(result, "length", len);
		cJSON_AddItemToObject(env, "result", result);
		return send_json(fd, write_mt, env);
	}

	cJSON *env = make_reply_envelope(id);
	cJSON_AddItemToObject(env, "error", make_error(-32601, "method not found"));
	return send_json(fd, write_mt, env);
}

static void handle_connection(struct monitor_client *cl) {
	int fd = cl->fd;
	pthread_mutex_t *write_mt = &cl->write_mt;
	int flag = 1;
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (void const *)&flag, sizeof(flag));

	send_hello(cl);

	char *line = xmalloc(MONITOR_LINE_MAX);
	for (;;) {
		ssize_t n = read_line(fd, line, MONITOR_LINE_MAX);
		if (n == RL_OVERFLOW) {
			cJSON *env = make_reply_envelope(NULL);
			cJSON_AddItemToObject(env, "error",
			                      make_error(-32700, "line too long"));
			if (send_json(fd, write_mt, env) < 0) break;
			continue;
		}
		if (n < 0) break; /* RL_EOF or RL_IOERR */
		if (n == 0) continue; /* blank line — protocol noise */
		cJSON *req = cJSON_Parse(line);
		if (!req) {
			cJSON *env = make_reply_envelope(NULL);
			cJSON_AddItemToObject(env, "error", make_error(-32700, "parse error"));
			if (send_json(fd, write_mt, env) < 0) break;
			continue;
		}
		int rc = dispatch_request(cl, req);
		cJSON_Delete(req);
		if (rc < 0) break;
	}
	free(line);
}

/* ----------------------------------------------------------------------- */
/* Accept thread                                                           */
/* ----------------------------------------------------------------------- */

/* Worker thread entry — owns one struct monitor_client for its lifetime,
 * unregisters and frees on exit. */
static void *client_worker(void *sptr) {
	struct monitor_client *cl = sptr;
	struct monitor_interface_private *mip = cl->mip;

	handle_connection(cl);

	/* Unregister + free. shutdown(SHUT_RDWR) by interface_free during
	 * shutdown may have already returned, in which case read_line broke. */
	pthread_mutex_lock(&mip->clients_mt);
	if (cl->prev) cl->prev->next = cl->next;
	else mip->clients_head = cl->next;
	if (cl->next) cl->next->prev = cl->prev;
	pthread_cond_broadcast(&mip->clients_done_cv);
	pthread_mutex_unlock(&mip->clients_mt);

	if (cl->fd >= 0) close(cl->fd);
	pthread_mutex_destroy(&cl->write_mt);
	free(cl);
	return NULL;
}

static void *handle_tcp_sock(void *sptr) {
	struct monitor_interface_private *mip = sptr;

	for (;;) {
		socklen_t ai_addrlen = mip->info->ai_addrlen;
		int new_fd = -1;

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
				new_fd = accept(mip->listenfd, mip->info->ai_addr, &ai_addrlen);
				break;
			}
		}

		if (new_fd < 0) {
			LOG_MOD_WARN("monitor", "accept() failed\n");
			continue;
		}

		struct monitor_client *cl = xmalloc(sizeof(*cl));
		*cl = (struct monitor_client){0};
		cl->mip = mip;
		cl->fd = new_fd;
		pthread_mutex_init(&cl->write_mt, NULL);

		/* Register before spawning so the worker doesn't race with
		 * shutdown enumeration. */
		pthread_mutex_lock(&mip->clients_mt);
		if (mip->shutting_down) {
			pthread_mutex_unlock(&mip->clients_mt);
			close(new_fd);
			pthread_mutex_destroy(&cl->write_mt);
			free(cl);
			continue;
		}
		cl->next = mip->clients_head;
		cl->prev = NULL;
		if (mip->clients_head) mip->clients_head->prev = cl;
		mip->clients_head = cl;
		pthread_mutex_unlock(&mip->clients_mt);

		if (pthread_create(&cl->tid, NULL, client_worker, cl) != 0) {
			LOG_MOD_WARN("monitor", "pthread_create failed\n");
			pthread_mutex_lock(&mip->clients_mt);
			if (cl->prev) cl->prev->next = cl->next;
			else mip->clients_head = cl->next;
			if (cl->next) cl->next->prev = cl->prev;
			pthread_mutex_unlock(&mip->clients_mt);
			close(new_fd);
			pthread_mutex_destroy(&cl->write_mt);
			free(cl);
			continue;
		}
		pthread_detach(cl->tid);

		LOG_MOD_DEBUG(1, "monitor", "client connected (worker thread spawned)\n");
	}
	return NULL;
}
