#ifndef RS97_RESUME_H
#define RS97_RESUME_H

/*
 * rs97_resume.h — Drop-in RetroFW 2.4+ Instant Resume & Quick-Access IPC helper.
 *
 * Protocol:
 *   - SIGUSR1: rs97-qamd requests "Save auto-resume state & exit cleanly"
 *              (triggered by Power-hold 1..4s or QAM "Save Snapshot & Power Off").
 *   - SIGUSR2: rs97-qamd requests "Quick Save State without exiting"
 *              (triggered by QAM "Quick Save State").
 *   - Env RS97_AUTO_RESUME=1: GMenuNX+ boot-resumed this process from a saved
 *              snapshot -> automatically load the auto-resume slot on startup!
 *   - rs97_toast(msg): Sends a non-blocking datagram to /tmp/rs97_toast.sock
 *              so rs97-qamd displays a crisp FG0 pill notification.
 */

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define RS97_STATE_CMD_PATH "/tmp/rs97_state_cmd"
#define RS97_RESUME_SLOT    9

static volatile sig_atomic_t g_rs97_snap_exit_req = 0;
static volatile sig_atomic_t g_rs97_quicksave_req = 0;

static void rs97_sigusr1_handler(int sig) {
	(void)sig;
	g_rs97_snap_exit_req = 1;
}

static void rs97_sigusr2_handler(int sig) {
	(void)sig;
	g_rs97_quicksave_req = 1;
}

static inline void rs97_resume_init(void) {
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = rs97_sigusr1_handler;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	sigaction(SIGUSR1, &sa, NULL);

	sa.sa_handler = rs97_sigusr2_handler;
	sigaction(SIGUSR2, &sa, NULL);
}

static inline int rs97_resume_is_auto_resume(void) {
	const char *v = getenv("RS97_AUTO_RESUME");
	return (v && v[0] == '1');
}

static inline int rs97_resume_consume_snapshot_req(void) {
	if (g_rs97_snap_exit_req) {
		g_rs97_snap_exit_req = 0;
		return 1;
	}
	return 0;
}

static inline int rs97_resume_consume_quicksave_req(void) {
	if (g_rs97_quicksave_req) {
		g_rs97_quicksave_req = 0;
		return 1;
	}
	return 0;
}

/*
 * Consumes a SIGUSR2 state command from rs97-qamd (/tmp/rs97_state_cmd):
 *   "SAVE <slot>" -> *out_is_load = 0, *out_slot = 0..8 (or 9 = Auto-Resume Snapshot)
 *   "LOAD <slot>" -> *out_is_load = 1, *out_slot = 0..8 (or 9 = Auto-Resume Snapshot)
 * Falls back to SAVE slot 0 if command file is absent.
 * Returns 1 if a command was pending, 0 otherwise.
 */
static inline int rs97_resume_consume_state_cmd(int *out_is_load, int *out_slot) {
	if (!g_rs97_quicksave_req) return 0;
	g_rs97_quicksave_req = 0;
	int is_load = 0;
	int slot = 0;
	FILE *f = fopen(RS97_STATE_CMD_PATH, "r");
	if (f) {
		char verb[16] = "";
		int s = 0;
		if (fscanf(f, "%15s %d", verb, &s) >= 1) {
			if (strcmp(verb, "LOAD") == 0) is_load = 1;
			if (s >= 0 && s <= RS97_RESUME_SLOT) slot = s;
		}
		fclose(f);
		unlink(RS97_STATE_CMD_PATH);
	}
	if (out_is_load) *out_is_load = is_load;
	if (out_slot) *out_slot = slot;
	return 1;
}

static inline void rs97_toast(const char *msg) {
	if (!msg || !msg[0]) return;
	int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
	if (fd < 0) return;
	struct sockaddr_un sun;
	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	strncpy(sun.sun_path, "/tmp/rs97_toast.sock", sizeof(sun.sun_path) - 1);
	(void)sendto(fd, msg, strlen(msg), MSG_DONTWAIT,
	             (const struct sockaddr *)&sun, sizeof(sun));
	close(fd);
}

#endif /* RS97_RESUME_H */
