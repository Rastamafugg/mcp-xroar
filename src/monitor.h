/** \file
 *
 *  \brief Ladybug monitor JSON-RPC target.
 *
 *  Project-private debug control plane parallel to gdb.c, intended for the
 *  Ladybug emulator-monitor-tester initiative. Speaks line-delimited
 *  JSON-RPC 2.0 over TCP. See wiki/implementation/xroar-monitor.md for the
 *  full protocol; this header exposes only the machine-facing interface.
 */

#ifndef XROAR_MONITOR_H_
#define XROAR_MONITOR_H_

#define MONITOR_DEFAULT_ENDPOINT "127.0.0.1:17654"
#define MONITOR_PROTOCOL_VERSION "0.4.0"

struct machine;
struct bp_session;

enum monitor_run_state {
	monitor_run_state_running = 0,
	monitor_run_state_halted,
};

struct monitor_interface;

/* Parse "host:port" or "port" (with the default host 127.0.0.1). Open a
 * blocking-accept thread. Returns NULL on failure. */
struct monitor_interface *monitor_interface_new(const char *endpoint,
                                                int halt_on_start,
                                                struct machine *m,
                                                struct bp_session *bps);

void monitor_interface_free(struct monitor_interface *mi);

/* Called by the machine run loop. Blocks while halted; returns the current
 * state when the emu thread is allowed to proceed. monitor_run_unlock must be
 * paired with each lock. */
enum monitor_run_state monitor_run_lock(struct monitor_interface *mi);
void monitor_run_unlock(struct monitor_interface *mi);

/* M4: emu-thread helpers; both must be called while monitor_run_lock is held. */
int monitor_run_take_step(struct monitor_interface *mi);
/* reason matches enum monitor_stop_reason in monitor.c: 1=pause, 2=breakpoint, 3=step. */
void monitor_mark_stopped(struct monitor_interface *mi, int reason, unsigned pc);
#define MONITOR_STOP_REASON_BREAKPOINT 2
#define MONITOR_STOP_REASON_STEP       3

#endif
