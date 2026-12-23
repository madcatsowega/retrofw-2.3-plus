/*
 * rs97-qamd — RS-97 Plus Hardware Dual-OSD (FG0) Quick Access Overlay,
 *             Live Performance HUD, System Toasts & Snapshot-Resume Daemon.
 *
 * Designed for Ingenic JZ4760B / RetroFW 2.3+ / Kernel+ #16:
 *   - Draws on native 320x480 RGB565 hardware plane FG0 (/dev/jz_osd0)
 *     at 0% compositing CPU with hardware color-key (0x0000 = transparent)
 *     and hardware global alpha translucency.
 *   - Uses cached shadow buffer -> uncached mmap dirty-row blit (< 1.5 ms).
 *   - Intercepts Brightness button (KEY_LEFTBRACE) via /proc/jz/backlight_key
 *     and Power hold 1..4s (KEY_POWER) via /proc/jz/power_key (while >4s
 *     emergency kernel hard-poweroff always stays active!).
 *   - Isolates input with EVIOCGRAB while the drop-down UI is visible.
 *   - Implements OnionOS/Steam-Deck-style Power-Off Snapshot & Instant Resume
 *     using SIGUSR1 + /tmp/active_session.env -> /home/retrofw/.resume_session.
 */

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <linux/soundcard.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "font8x8.h"
#include "jz_osd0.h"

/* Native Y030XX067A IPS dimensions (4:3 physical -> 1x2 physical pixels = 1 square px) */
#define OSD_W 320
#define OSD_H 480

#define ACTIVE_SESSION_PATH "/tmp/active_session.env"
#define RESUME_SESSION_PATH "/home/retrofw/.resume_session"
#define RESUME_SESSION_TMP  "/home/retrofw/.resume_session.tmp"
#define STATE_CMD_PATH      "/tmp/rs97_state_cmd"
#define THUMBS_DIR          "/home/retrofw/.rs97_thumbs"
#define QAM_CONF_PATH       "/home/retrofw/.rs97_qam.conf"
#define TOAST_SOCK_PATH     "/tmp/rs97_toast.sock"
#define SCREENSHOT_DIR      "/media/RETROFW/screenshots"

#define THUMB_W 104
#define THUMB_H 78
#define RESUME_SLOT 9  /* Slot 9 = Auto-Resume Snapshot (exposed as AUTO (9)) */
#define STATE_SLOTS 10 /* Slots 0..8 + Slot 9 (Auto-Resume Snapshot) */

/* MidnightMinimal-inspired RGB565 palette (NEVER use 0x0000 inside UI; 0x0000 = transparent!) */
#define RGB565(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | (((b) & 0xF8) >> 3)))

#define COL_TRANSP     0x0000
#define COL_BG         RGB565(14, 18, 28)   /* Deep slate glass */
#define COL_HEADER     RGB565(20, 26, 42)   /* Header bar */
#define COL_ROW_ALT    RGB565(18, 23, 36)   /* Subtle alternating row */
#define COL_ROW_SEL    RGB565(34, 52, 86)   /* Selected row highlight */
#define COL_BORDER     RGB565(56, 78, 118)  /* Outer border */
#define COL_ACCENT     RGB565(56, 204, 255) /* Cyan accent */
#define COL_TEXT       RGB565(238, 244, 252)/* Crisp white */
#define COL_MUTED      RGB565(148, 164, 192)/* Secondary text */
#define COL_BAR_BG     RGB565(32, 40, 58)   /* Slider track */
#define COL_BAR_FILL   RGB565(56, 204, 255) /* Slider fill */
#define COL_GREEN      RGB565(72, 224, 120) /* Good FPS / Battery */
#define COL_AMBER      RGB565(250, 192, 56) /* Medium FPS / Warn */
#define COL_RED        RGB565(245, 86, 96)  /* Low FPS / Danger */
#define COL_PILL_BG    RGB565(12, 16, 24)   /* HUD / Toast pill bg */
#define COL_SCAN_SUB   RGB565(8, 8, 8)      /* Subtle CRT scanline (non-zero!) */
#define COL_SCAN_STR   RGB565(4, 4, 4)      /* Strong CRT scanline (non-zero!) */
#define COL_NIGHT_AMB  RGB565(255, 138, 20) /* Warm amber blue-light filter */
#define COL_NIGHT_GRID RGB565(28, 14, 4)    /* Warm dark grid over night tint */
#define COL_GBC_GRID   RGB565(12, 16, 10)   /* Authentic GBC dark olive-charcoal matrix */
#define COL_GBA_GRID   RGB565(10, 12, 14)   /* Fine GBA TFT matrix */
#define COL_GRILLE_R   RGB565(68, 14, 14)   /* Trinitron subtle R phosphor */
#define COL_GRILLE_G   RGB565(14, 68, 14)   /* Trinitron subtle G phosphor */
#define COL_GRILLE_B   RGB565(14, 14, 68)   /* Trinitron subtle B phosphor */

typedef enum {
	HUD_OFF  = 0,
	HUD_FPS  = 1,
	HUD_FULL = 2,
} HudMode;

typedef enum {
	HUD_TL = 0,
	HUD_TR = 1,
	HUD_BL = 2,
	HUD_BR = 3,
} HudPos;

typedef enum {
	OVL_OFF        = 0,
	OVL_CRT_LIGHT  = 1,
	OVL_CRT_STRONG = 2,
	OVL_CRT_GRILLE = 3,
	OVL_GBC_LCD    = 4,
	OVL_GBA_LCD    = 5,
	OVL_COUNT
} OverlayMode;

typedef enum {
	IPU_FLT_SMOOTH = 0,
	IPU_FLT_CRISP  = 1,
	IPU_FLT_SHARP  = 2,
	IPU_FLT_COUNT
} IpuFilterMode;

typedef enum {
	ITEM_BRIGHTNESS = 0,
	ITEM_NIGHT_TINT,
	ITEM_HUD_MODE,
	ITEM_HUD_POS,
	ITEM_CPU_CLOCK,
	ITEM_SCALING,
	ITEM_IPU_FILTER,
	ITEM_OVERLAY,
	ITEM_SAVE_STATE,
	ITEM_LOAD_STATE,
	ITEM_SCREENSHOT,
	ITEM_SAVE_POWEROFF,
	ITEM_QUIT_GAME,
	ITEM_COUNT
} MenuItemId;

typedef struct {
	bool active;
	pid_t pid;
	char title[96];
	char exec_path[256];
	char command[512];
	char params[512];
	char rom_file[256];
} ActiveSession;

typedef struct {
	int osd_fd;
	int ev_fd;
	int toast_fd;
	uint16_t *osd_mmap;
	uint32_t osd_size;
	uint16_t shadow[OSD_W * OSD_H];

	bool menu_open;
	bool grabbed;
	int selected;
	int menu_items[ITEM_COUNT];
	int menu_item_count;

	/* Live settings */
	int brightness;    /* 0..100 */
	int saved_bright;  /* non-zero restore value */
	int night_warmth;  /* 0..100 warm amber blue-light filter */
	int saved_warmth;  /* non-zero restore value for quick toggle */
	HudMode hud_mode;
	HudPos hud_pos;
	int cpu_mhz;       /* 420..816 MHz (/proc/jz/clock dual-tier) */
	int ipu_ratio;     /* 0=Full, 1=Aspect, 2=1:1, 3=4:3 */
	IpuFilterMode ipu_filter; /* 0=Smooth, 1=Crisp, 2=Sharp */
	OverlayMode ovl_mode;     /* CRT / GBC LCD / GBA LCD */
	int state_slot;           /* 0..8 + RESUME_SLOT (9) shared Save/Load State slot */

	/* Cached slot thumbnail preview */
	int thumb_loaded_slot;
	bool thumb_exists;        /* true if either thumb or native state exists */
	bool thumb_has_img;       /* true if thumb_buf has valid 120x90 RGB565 pixels */
	char thumb_meta[36];      /* e.g. "SAVED  08:57" or "IN-EMU STATE" or "EMPTY" */
	uint16_t thumb_buf[THUMB_W * THUMB_H];

	/* Telemetry */
	uint32_t prev_flips;
	uint64_t prev_sample_ms;
	uint64_t prev_cpu_tot;
	uint64_t prev_cpu_idle;
	uint64_t prev_aux_busy;
	uint64_t prev_aux_tot;
	bool prev_aux_ok;
	uint64_t prev_gpu_us;
	bool prev_gpu_ok;
	bool stats_primed;

	int cur_fps;
	int cur_cpu_pct;
	int cur_aux_pct;
	bool cur_aux_active;
	int cur_gpu_pct;
	bool cur_gpu_active;
	int ram_used_mb;
	int ram_total_mb;
	int ram_pct;
	int cur_mhz;
	int batt_pct;      /* -1 = charging */
	int batt_samples[4];
	int batt_idx;
	int batt_cnt;
	uint64_t last_batt_ms;
	bool warned_15;
	bool warned_5;

	/* Toast notification */
	char toast_msg[64];
	uint64_t toast_until_ms;

	/* Modal banner (saving/powering off) */
	bool modal_active;
	char modal_line1[64];
	char modal_line2[64];

	/* Active game session */
	ActiveSession session;

	/* Track current hardware state to avoid redundant ioctls */
	struct jz_osd0_state hw_state;
	bool hw_state_valid;
} QamApp;

static volatile sig_atomic_t g_running = 1;

static void handle_term(int sig) {
	(void)sig;
	g_running = 0;
}

static uint64_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void write_proc_str(const char *path, const char *val) {
	int fd = open(path, O_WRONLY);
	if (fd >= 0) {
		ssize_t r = write(fd, val, strlen(val));
		(void)r;
		close(fd);
	}
}

static int read_proc_int(const char *path, int fallback) {
	FILE *f = fopen(path, "r");
	if (!f) return fallback;
	int v = fallback;
	if (fscanf(f, "%d", &v) != 1) v = fallback;
	fclose(f);
	return v;
}

/* =========================================================================
 * Hardware Controls (Backlight, Mixer, CPU Clock, Battery, IPU)
 * ========================================================================= */

static int hw_get_backlight(void) {
	int v = read_proc_int("/proc/jz/backlight", 70);
	if (v < 0) v = 0;
	if (v > 100) v = 100;
	return v;
}

static void hw_set_backlight(int v) {
	if (v < 0) v = 0;
	if (v > 100) v = 100;
	char buf[16];
	snprintf(buf, sizeof(buf), "%d\n", v);
	write_proc_str("/proc/jz/backlight", buf);
}

static int hw_get_clock_mhz(void) {
	FILE *f = fopen("/proc/jz/clock", "r");
	if (!f) return 660;
	char buf[128];
	int mhz = 660;
	if (fgets(buf, sizeof(buf), f)) {
		char *p = buf;
		while (*p && !isdigit((unsigned char)*p)) p++;
		if (*p) mhz = atoi(p);
		if (mhz > 10000) mhz /= 1000000; /* handle Hz if ever printed */
	}
	fclose(f);
	if (mhz < 200 || mhz > 900) mhz = 660;
	return mhz;
}

static void hw_set_clock_mhz(int mhz) {
	if (mhz < 240) mhz = 240;
	if (mhz > 816) mhz = 816; /* Kernel+ dual-tier max (708..816 uses relaxed 1:3:6:6 bus) */
	char buf[16];
	snprintf(buf, sizeof(buf), "%d\n", mhz);
	write_proc_str("/proc/jz/clock", buf);
}

static int hw_sample_battery(QamApp *app) {
	int raw = read_proc_int("/proc/jz/battery", -1);
	if (raw < 0 || raw > 10000) {
		app->batt_cnt = 0;
		app->batt_idx = 0;
		return -1; /* charging / AC */
	}
	app->batt_samples[app->batt_idx] = raw;
	app->batt_idx = (app->batt_idx + 1) & 3;
	if (app->batt_cnt < 4) app->batt_cnt++;
	int sum = 0;
	for (int i = 0; i < app->batt_cnt; i++) sum += app->batt_samples[i];
	int mv = sum / app->batt_cnt;

	static const int mv_pts[]  = {3500, 3620, 3720, 3820, 3930, 4080};
	static const int pct_pts[] = {   0,   15,   40,   60,   80,  100};
	if (mv <= mv_pts[0]) return 0;
	if (mv >= mv_pts[5]) return 100;
	for (int i = 0; i < 5; i++) {
		if (mv <= mv_pts[i + 1]) {
			return pct_pts[i] + (mv - mv_pts[i]) * (pct_pts[i + 1] - pct_pts[i]) /
			                    (mv_pts[i + 1] - mv_pts[i]);
		}
	}
	return 100;
}

/* =========================================================================
 * Settings Persistence (/home/retrofw/.rs97_qam.conf)
 * ========================================================================= */

static void qam_load_conf(QamApp *app) {
	app->hud_mode = HUD_OFF;
	app->hud_pos = HUD_TL;
	app->ovl_mode = OVL_OFF;
	app->ipu_filter = IPU_FLT_SMOOTH;
	app->night_warmth = 0;
	app->saved_warmth = 50;

	FILE *f = fopen(QAM_CONF_PATH, "r");
	if (!f) return;
	char line[128];
	while (fgets(line, sizeof(line), f)) {
		char *eq = strchr(line, '=');
		if (!eq) continue;
		*eq = '\0';
		int val = atoi(eq + 1);
		if (strcmp(line, "hud_mode") == 0 && val >= 0 && val <= 2)
			app->hud_mode = (HudMode)val;
		else if (strcmp(line, "hud_pos") == 0 && val >= 0 && val <= 3)
			app->hud_pos = (HudPos)val;
		else if ((strcmp(line, "ovl_mode") == 0 || strcmp(line, "crt_mode") == 0) &&
		         val >= 0 && val < OVL_COUNT)
			app->ovl_mode = (OverlayMode)val;
		else if (strcmp(line, "ipu_filter") == 0 && val >= 0 && val < IPU_FLT_COUNT)
			app->ipu_filter = (IpuFilterMode)val;
		else if (strcmp(line, "night_warmth") == 0 && val >= 0 && val <= 100) {
			app->night_warmth = val;
			if (val > 0) app->saved_warmth = val;
		}
	}
	fclose(f);
}

static void qam_save_conf(const QamApp *app) {
	FILE *f = fopen(QAM_CONF_PATH, "w");
	if (!f) return;
	fprintf(f, "hud_mode=%d\n", (int)app->hud_mode);
	fprintf(f, "hud_pos=%d\n", (int)app->hud_pos);
	fprintf(f, "ovl_mode=%d\n", (int)app->ovl_mode);
	fprintf(f, "ipu_filter=%d\n", (int)app->ipu_filter);
	fprintf(f, "night_warmth=%d\n", app->night_warmth);
	fflush(f);
	fsync(fileno(f));
	fclose(f);
}

/* =========================================================================
 * Active Session Detection (/tmp/active_session.env)
 * ========================================================================= */

static void trim_crlf(char *s) {
	size_t n = strlen(s);
	while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r')) s[--n] = '\0';
}

static bool pid_is_alive(pid_t pid) {
	if (pid <= 1) return false;
	return (kill(pid, 0) == 0 || errno == EPERM);
}

/* If PID is a /bin/sh wrapper, find its foreground child so SIGUSR1 hits the real emulator */
static pid_t resolve_leaf_pid(pid_t root_pid) {
	if (root_pid <= 1) return root_pid;
	char comm_path[64], comm[64] = "";
	snprintf(comm_path, sizeof(comm_path), "/proc/%d/comm", (int)root_pid);
	FILE *cf = fopen(comm_path, "r");
	if (cf) {
		if (fgets(comm, sizeof(comm), cf)) trim_crlf(comm);
		fclose(cf);
	}
	if (strcmp(comm, "sh") != 0 && strcmp(comm, "ash") != 0 && strcmp(comm, "busybox") != 0)
		return root_pid;

	DIR *d = opendir("/proc");
	if (!d) return root_pid;
	struct dirent *de;
	pid_t found = root_pid;
	while ((de = readdir(d)) != NULL) {
		if (!isdigit((unsigned char)de->d_name[0])) continue;
		pid_t p = (pid_t)atoi(de->d_name);
		if (p <= 1 || p == root_pid) continue;
		char stat_path[64];
		snprintf(stat_path, sizeof(stat_path), "/proc/%d/stat", (int)p);
		FILE *sf = fopen(stat_path, "r");
		if (!sf) continue;
		char sbuf[256];
		if (fgets(sbuf, sizeof(sbuf), sf)) {
			char *rp = strrchr(sbuf, ')');
			if (rp) {
				char state = 0;
				int ppid = 0;
				if (sscanf(rp + 2, "%c %d", &state, &ppid) == 2 && ppid == (int)root_pid) {
					found = p;
					fclose(sf);
					break;
				}
			}
		}
		fclose(sf);
	}
	closedir(d);
	return found;
}

static void refresh_active_session(QamApp *app) {
	memset(&app->session, 0, sizeof(app->session));
	FILE *f = fopen(ACTIVE_SESSION_PATH, "r");
	if (!f) return;

	char line[640];
	while (fgets(line, sizeof(line), f)) {
		trim_crlf(line);
		char *eq = strchr(line, '=');
		if (!eq) continue;
		*eq = '\0';
		const char *k = line;
		const char *v = eq + 1;
		if (strcmp(k, "PID") == 0)
			app->session.pid = (pid_t)atoi(v);
		else if (strcmp(k, "TITLE") == 0)
			snprintf(app->session.title, sizeof(app->session.title), "%s", v);
		else if (strcmp(k, "EXEC") == 0)
			snprintf(app->session.exec_path, sizeof(app->session.exec_path), "%s", v);
		else if (strcmp(k, "COMMAND") == 0)
			snprintf(app->session.command, sizeof(app->session.command), "%s", v);
		else if (strcmp(k, "PARAMS") == 0)
			snprintf(app->session.params, sizeof(app->session.params), "%s", v);
		else if (strcmp(k, "ROM_FILE") == 0)
			snprintf(app->session.rom_file, sizeof(app->session.rom_file), "%s", v);
	}
	fclose(f);

	if (app->session.pid > 1 && pid_is_alive(app->session.pid)) {
		app->session.active = true;
	} else {
		app->session.active = false;
		app->session.pid = 0;
	}
}

/* =========================================================================
 * Software Drawing Primitives on 320x480 RGB565 Shadow Buffer
 * Note: Y coordinates are in native 480-row space (2 rows = 1 physical square px)
 * ========================================================================= */

static inline void put_px(QamApp *app, int x, int y, uint16_t col) {
	if ((unsigned)x < OSD_W && (unsigned)y < OSD_H)
		app->shadow[y * OSD_W + x] = col;
}

static void fill_rect(QamApp *app, int x, int y, int w, int h, uint16_t col) {
	if (x < 0) { w += x; x = 0; }
	if (y < 0) { h += y; y = 0; }
	if (x + w > OSD_W) w = OSD_W - x;
	if (y + h > OSD_H) h = OSD_H - y;
	if (w <= 0 || h <= 0) return;
	for (int row = y; row < y + h; row++) {
		uint16_t *dst = &app->shadow[row * OSD_W + x];
		for (int i = 0; i < w; i++) dst[i] = col;
	}
}

static void draw_rect_outline(QamApp *app, int x, int y, int w, int h, uint16_t col) {
	fill_rect(app, x, y, w, 2, col);
	fill_rect(app, x, y + h - 2, w, 2, col);
	fill_rect(app, x, y, 1, h, col);
	fill_rect(app, x + w - 1, y, 1, h, col);
}

/* Draw crisp 8x8 glyph scaled 1x2 -> 8x16 physical pixels (exact 1:1 visual aspect!) */
static void draw_char_1x2(QamApp *app, int x, int y, char c, uint16_t fg) {
	if (c < 32 || c > 126) c = ' ';
	const uint8_t *glyph = FONT8X8[c - 32];
	for (int row = 0; row < 8; row++) {
		uint8_t bits = glyph[row];
		if (!bits) continue;
		int py = y + row * 2;
		for (int col = 0; col < 8; col++) {
			if (bits & (0x80 >> col)) {
				put_px(app, x + col, py, fg);
				put_px(app, x + col, py + 1, fg);
			}
		}
	}
}

/* Compact 6-px horizontal advance (tighter crisp UI text) or 7-px advance */
static void draw_text(QamApp *app, int x, int y, const char *s, uint16_t fg, int max_chars) {
	int drawn = 0;
	while (*s && (max_chars <= 0 || drawn < max_chars)) {
		draw_char_1x2(app, x, y, *s, fg);
		x += 8;
		s++;
		drawn++;
	}
}

static void draw_text_right(QamApp *app, int right_x, int y, const char *s, uint16_t fg) {
	int len = (int)strlen(s);
	draw_text(app, right_x - len * 8, y, s, fg, 0);
}

static void draw_text_center(QamApp *app, int cx, int y, const char *s, uint16_t fg) {
	int len = (int)strlen(s);
	draw_text(app, cx - (len * 8) / 2, y, s, fg, 0);
}

/* =========================================================================
 * Hardware Plane Commit (/dev/jz_osd0)
 * ========================================================================= */

static void osd_set_hw_state(QamApp *app, bool enabled, bool alpha_en, uint8_t alpha) {
#ifdef RS97_HOST_TEST
	app->hw_state.enabled = enabled ? 1 : 0;
	app->hw_state.alpha_en = alpha_en ? 1 : 0;
	app->hw_state.alpha = alpha;
	app->hw_state.colorkey_en = 1;
	app->hw_state.colorkey_rgb = 0x000000;
	app->hw_state_valid = true;
#else
	struct jz_osd0_state st;
	st.enabled = enabled ? 1 : 0;
	st.alpha_en = alpha_en ? 1 : 0;
	st.alpha = alpha;
	st.colorkey_en = 1;
	st.colorkey_rgb = 0x000000;
	if (app->hw_state_valid &&
	    memcmp(&st, &app->hw_state, sizeof(st)) == 0) {
		return;
	}
	if (app->osd_fd >= 0 && ioctl(app->osd_fd, JZ_OSD0_IOC_SET_STATE, &st) == 0) {
		app->hw_state = st;
		app->hw_state_valid = true;
	}
#endif
}

static void osd_blit_full(QamApp *app) {
#ifndef RS97_HOST_TEST
	if (app->osd_mmap) {
		memcpy(app->osd_mmap, app->shadow, OSD_W * OSD_H * sizeof(uint16_t));
		struct jz_osd0_flush fl = {0, OSD_H};
		ioctl(app->osd_fd, JZ_OSD0_IOC_FLUSH, &fl);
	}
#else
	(void)app;
#endif
}

/* =========================================================================
 * Telemetry Sampling (1 Hz)
 * ========================================================================= */

static void sample_telemetry(QamApp *app) {
	uint64_t t = now_ms();

	/* Hardware flip count + clock */
	uint32_t flips = 0;
#ifndef RS97_HOST_TEST
	struct jz_osd0_info info;
	if (app->osd_fd >= 0 && ioctl(app->osd_fd, JZ_OSD0_IOC_GET_INFO, &info) == 0) {
		flips = info.flip_count;
		app->ipu_ratio = (int)info.ipu_ratio;
		if (info.ipu_filter < IPU_FLT_COUNT)
			app->ipu_filter = (IpuFilterMode)info.ipu_filter;
	}
#endif
	app->cur_mhz = hw_get_clock_mhz();

	/* CPU % from /proc/stat */
	uint64_t cpu_tot = 0, cpu_idle = 0;
	FILE *f = fopen("/proc/stat", "r");
	if (f) {
		unsigned long long u=0, n=0, s=0, id=0, io=0, irq=0, sirq=0;
		if (fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu",
		           &u, &n, &s, &id, &io, &irq, &sirq) >= 4) {
			cpu_idle = id + io;
			cpu_tot = u + n + s + id + io + irq + sirq;
		}
		fclose(f);
	}

	/* AUX % from /proc/jz_aux_stat ("active=1 busy=... total=...") */
	uint64_t aux_busy = 0, aux_tot = 0;
	bool aux_ok = false;
	f = fopen("/proc/jz_aux_stat", "r");
	if (f) {
		int aux_active = 0;
		unsigned long long b = 0, tot = 0;
		if (fscanf(f, "active=%d busy=%llu total=%llu", &aux_active, &b, &tot) == 3 && aux_active) {
			aux_busy = b;
			aux_tot = tot;
			aux_ok = true;
		}
		fclose(f);
	}

	/* GC200 % from /proc/gc200_stat ("active=1 busy_us=... submits=...") */
	uint64_t gpu_us = 0;
	bool gpu_ok = false;
	f = fopen("/proc/gc200_stat", "r");
	if (f) {
		int gpu_active = 0;
		unsigned long long us = 0;
		if (fscanf(f, "active=%d busy_us=%llu", &gpu_active, &us) == 2 && gpu_active) {
			gpu_us = us;
			gpu_ok = true;
		}
		fclose(f);
	}

	/* RAM usage from /proc/meminfo (Linux 2.6: used = Total - Free - Buffers - Cached) */
	f = fopen("/proc/meminfo", "r");
	if (f) {
		unsigned long long mem_tot = 0, mem_free = 0, buffers = 0, cached = 0;
		char line[96];
		int found = 0;
		while (found < 4 && fgets(line, sizeof(line), f)) {
			unsigned long long v = 0;
			if (sscanf(line, "MemTotal: %llu kB", &v) == 1) { mem_tot = v; found++; }
			else if (sscanf(line, "MemFree: %llu kB", &v) == 1) { mem_free = v; found++; }
			else if (sscanf(line, "Buffers: %llu kB", &v) == 1) { buffers = v; found++; }
			else if (sscanf(line, "Cached: %llu kB", &v) == 1) { cached = v; found++; }
		}
		fclose(f);
		if (mem_tot > 0) {
			unsigned long long avail = mem_free + buffers + cached;
			unsigned long long used = (mem_tot > avail) ? (mem_tot - avail) : 0;
			app->ram_used_mb = (int)((used + 512ULL) / 1024ULL);
			app->ram_total_mb = (int)((mem_tot + 512ULL) / 1024ULL);
			app->ram_pct = (int)((used * 100ULL + mem_tot / 2ULL) / mem_tot);
			if (app->ram_pct > 100) app->ram_pct = 100;
		}
	}

	if (app->stats_primed && t > app->prev_sample_ms) {
		uint64_t dt_ms = t - app->prev_sample_ms;
		uint32_t dflips = flips - app->prev_flips;
		app->cur_fps = (int)((dflips * 1000ULL + dt_ms / 2) / dt_ms);
		if (app->cur_fps > 999) app->cur_fps = 999;

		uint64_t dct = cpu_tot - app->prev_cpu_tot;
		uint64_t dci = cpu_idle - app->prev_cpu_idle;
		if (dct > 0) {
			int pct = (int)(((dct - dci) * 100ULL) / dct);
			if (pct < 0) pct = 0;
			if (pct > 100) pct = 100;
			app->cur_cpu_pct = pct;
		}

		if (aux_ok) {
			app->cur_aux_active = true;
			if (app->prev_aux_ok && aux_tot > app->prev_aux_tot && aux_busy >= app->prev_aux_busy) {
				uint64_t dat = aux_tot - app->prev_aux_tot;
				uint64_t dab = aux_busy - app->prev_aux_busy;
				int pct = (int)((dab * 100ULL + dat / 2) / dat);
				if (pct > 100) pct = 100;
				app->cur_aux_pct = pct;
			} else if (aux_tot > 0 && aux_busy <= aux_tot) {
				int pct = (int)((aux_busy * 100ULL + aux_tot / 2) / aux_tot);
				if (pct > 100) pct = 100;
				app->cur_aux_pct = pct;
			} else {
				app->cur_aux_pct = 0;
			}
		} else {
			app->cur_aux_active = false;
			app->cur_aux_pct = 0;
		}

		if (gpu_ok) {
			app->cur_gpu_active = true;
			if (app->prev_gpu_ok && gpu_us >= app->prev_gpu_us && dt_ms > 0) {
				uint64_t dg = gpu_us - app->prev_gpu_us;
				int pct = (int)((dg * 100ULL + dt_ms * 500ULL) / (dt_ms * 1000ULL));
				if (pct > 100) pct = 100;
				app->cur_gpu_pct = pct;
			} else {
				app->cur_gpu_pct = 0;
			}
		} else {
			app->cur_gpu_active = false;
			app->cur_gpu_pct = 0;
		}
	}

	app->prev_flips = flips;
	app->prev_sample_ms = t;
	app->prev_cpu_tot = cpu_tot;
	app->prev_cpu_idle = cpu_idle;
	app->prev_aux_busy = aux_busy;
	app->prev_aux_tot = aux_tot;
	app->prev_aux_ok = aux_ok;
	app->prev_gpu_us = gpu_us;
	app->prev_gpu_ok = gpu_ok;
	app->stats_primed = true;
}

/* =========================================================================
 * Toast Notifications
 * ========================================================================= */

static void show_toast(QamApp *app, const char *msg, uint64_t duration_ms) {
	snprintf(app->toast_msg, sizeof(app->toast_msg), "%s", msg);
	app->toast_until_ms = now_ms() + duration_ms;
}

/* =========================================================================
 * Screenshot Capture (/dev/fb0 -> 24-bit BMP)
 * ========================================================================= */

static bool capture_screenshot(QamApp *app) {
	mkdir(SCREENSHOT_DIR, 0755);
	int fb = open("/dev/fb0", O_RDONLY);
	if (fb < 0) return false;

	struct fb_var_screeninfo vinfo;
	struct fb_fix_screeninfo finfo;
	if (ioctl(fb, FBIOGET_VSCREENINFO, &vinfo) < 0 ||
	    ioctl(fb, FBIOGET_FSCREENINFO, &finfo) < 0) {
		close(fb);
		return false;
	}

	int w = (int)vinfo.xres;
	int h = (int)vinfo.yres;
	int bpp = (int)vinfo.bits_per_pixel;
	if (w <= 0 || h <= 0 || (bpp != 16 && bpp != 32)) {
		close(fb);
		return false;
	}

	uint8_t *map = mmap(NULL, finfo.smem_len, PROT_READ, MAP_SHARED, fb, 0);
	if (map == MAP_FAILED) {
		close(fb);
		return false;
	}

	/* Find next free filename */
	char path[256];
	int idx = 1;
	for (; idx < 9999; idx++) {
		snprintf(path, sizeof(path), "%s/shot_%04d.bmp", SCREENSHOT_DIR, idx);
		struct stat st;
		if (stat(path, &st) != 0) break;
	}

	FILE *out = fopen(path, "wb");
	if (!out) {
		munmap(map, finfo.smem_len);
		close(fb);
		return false;
	}

	int row_stride = (w * 3 + 3) & ~3;
	uint32_t img_size = (uint32_t)(row_stride * h);
	uint32_t file_size = 54 + img_size;
	uint8_t hdr[54] = {0};
	hdr[0] = 'B'; hdr[1] = 'M';
	memcpy(hdr + 2, &file_size, 4);
	uint32_t off = 54; memcpy(hdr + 10, &off, 4);
	uint32_t bih = 40; memcpy(hdr + 14, &bih, 4);
	int32_t bw = w, bh = h;
	memcpy(hdr + 18, &bw, 4);
	memcpy(hdr + 22, &bh, 4);
	uint16_t planes = 1, bits = 24;
	memcpy(hdr + 26, &planes, 2);
	memcpy(hdr + 28, &bits, 2);
	memcpy(hdr + 34, &img_size, 4);
	fwrite(hdr, 1, 54, out);

	uint8_t *row_buf = calloc(1, (size_t)row_stride);
	const uint8_t *base = map + (size_t)vinfo.yoffset * finfo.line_length;
	for (int y = h - 1; y >= 0; y--) {
		const uint8_t *src = base + (size_t)y * finfo.line_length;
		if (bpp == 16) {
			const uint16_t *p16 = (const uint16_t *)src;
			for (int x = 0; x < w; x++) {
				uint16_t c = p16[x];
				uint8_t r = (uint8_t)(((c >> 11) & 0x1F) * 255 / 31);
				uint8_t g = (uint8_t)(((c >> 5)  & 0x3F) * 255 / 63);
				uint8_t b = (uint8_t)((c & 0x1F) * 255 / 31);
				row_buf[x * 3 + 0] = b;
				row_buf[x * 3 + 1] = g;
				row_buf[x * 3 + 2] = r;
			}
		} else {
			const uint32_t *p32 = (const uint32_t *)src;
			for (int x = 0; x < w; x++) {
				uint32_t c = p32[x];
				row_buf[x * 3 + 0] = (uint8_t)(c & 0xFF);
				row_buf[x * 3 + 1] = (uint8_t)((c >> 8) & 0xFF);
				row_buf[x * 3 + 2] = (uint8_t)((c >> 16) & 0xFF);
			}
		}
		fwrite(row_buf, 1, (size_t)row_stride, out);
	}
	free(row_buf);
	fflush(out);
	fsync(fileno(out));
	fclose(out);
	munmap(map, finfo.smem_len);
	close(fb);

	char msg[64];
	snprintf(msg, sizeof(msg), "Saved shot_%04d.bmp", idx);
	show_toast(app, msg, 2200);
	return true;
}

/* =========================================================================
 * Save-State Slot Thumbnails & Native Emulator Slot Probing
 * ========================================================================= */

/* Extract unescaped ROM basename & stem from session.rom_file or session.command */
static void get_session_rom_names(const QamApp *app, char *base_out, size_t bsz,
                                  char *stem_out, size_t ssz) {
	base_out[0] = '\0';
	stem_out[0] = '\0';
	char raw[512] = "";
	if (app->session.rom_file[0]) {
		snprintf(raw, sizeof(raw), "%s", app->session.rom_file);
	} else if (app->session.command[0]) {
		/* Unescape shell backslashes from the argument after the executable */
		const char *sp = strchr(app->session.command, ' ');
		if (sp) {
			while (*sp == ' ') sp++;
			size_t j = 0;
			for (size_t i = 0; sp[i] && j + 1 < sizeof(raw); i++) {
				if (sp[i] == '\\' && sp[i + 1]) i++;
				else if (sp[i] == '"' || sp[i] == '\'') continue;
				raw[j++] = sp[i];
			}
			raw[j] = '\0';
		}
	}
	if (!raw[0]) {
		snprintf(base_out, bsz, "%s", app->session.title);
		snprintf(stem_out, ssz, "%s", app->session.title);
		return;
	}
	const char *slash = strrchr(raw, '/');
	const char *base = slash ? (slash + 1) : raw;
	snprintf(base_out, bsz, "%s", base);
	snprintf(stem_out, ssz, "%s", base);
	char *dot = strrchr(stem_out, '.');
	if (dot && dot > stem_out) *dot = '\0';
}

static uint64_t compute_game_hash(const QamApp *app) {
	char base[256], stem[256];
	get_session_rom_names(app, base, sizeof(base), stem, sizeof(stem));
	const char *key = base[0] ? base : app->session.title;
	uint64_t h = 1469598103934665603ULL;
	for (const unsigned char *p = (const unsigned char *)key; *p; p++) {
		h ^= (uint64_t)(*p);
		h *= 1099511628211ULL;
	}
	return h;
}

static void get_slot_thumb_path(const QamApp *app, int slot, char *out, size_t sz) {
	uint64_t h = compute_game_hash(app);
	snprintf(out, sz, "%s/%016llx_s%d.rgb565", THUMBS_DIR, (unsigned long long)h, slot);
}

static bool probe_native_slot_exists(const QamApp *app, int slot, time_t *out_mtime) {
	char path[512];
	struct stat st;

	/* Super Mario 64+ uses fixed paths under /media/RETROFW/.sm64-port */
	if (strstr(app->session.exec_path, "sm64") || strstr(app->session.command, "sm64")) {
		if (slot == RESUME_SLOT)
			snprintf(path, sizeof(path), "/media/RETROFW/.sm64-port/sm64_savestate.quick");
		else
			snprintf(path, sizeof(path), "/media/RETROFW/.sm64-port/sm64_savestate.%02d", slot + 1);
		if (stat(path, &st) == 0 && st.st_size > 0) {
			if (out_mtime) *out_mtime = st.st_mtime;
			return true;
		}
		return false;
	}

	char base[256], stem[256];
	get_session_rom_names(app, base, sizeof(base), stem, sizeof(stem));
	if (!stem[0]) return false;

	if (slot == RESUME_SLOT) {
		const char *resume_patterns[] = {
			"/home/retrofw/.fceux/fcs/%s.fc9.rs97",
			"/home/retrofw/.gambatte/saves/%s.state9",
			"/home/retrofw/.gpsp/%s_9.rts",
			"/home/retrofw/.picodrive/sstates/%s.gs9",
			"/home/retrofw/.pocketsnes/%s.rs97resume.sv",
		};
		for (size_t i = 0; i < sizeof(resume_patterns) / sizeof(resume_patterns[0]); i++) {
			snprintf(path, sizeof(path), resume_patterns[i], stem);
			if (stat(path, &st) == 0 && st.st_size > 0) {
				if (out_mtime) *out_mtime = st.st_mtime;
				return true;
			}
		}
		if (base[0]) {
			snprintf(path, sizeof(path), "/home/retrofw/.temper/save_states/%s_rs97resume.svs", base);
			if (stat(path, &st) == 0 && st.st_size > 0) {
				if (out_mtime) *out_mtime = st.st_mtime;
				return true;
			}
		}
		return false;
	}

	const char *patterns[] = {
		"/home/retrofw/.fceux/fcs/%s.fc%d",
		"/home/retrofw/.gambatte/saves/%s.state%d",
		"/home/retrofw/.gpsp/%s_%d.rts",
		"/home/retrofw/.picodrive/sstates/%s.gs%d",
		"/home/retrofw/.pocketsnes/%s.sv%d",
	};
	for (size_t i = 0; i < sizeof(patterns) / sizeof(patterns[0]); i++) {
		snprintf(path, sizeof(path), patterns[i], stem, slot);
		if (stat(path, &st) == 0 && st.st_size > 0) {
			if (out_mtime) *out_mtime = st.st_mtime;
			return true;
		}
	}
	/* Temper uses full rom filename (with extension) + _<slot>.svs */
	if (base[0]) {
		snprintf(path, sizeof(path), "/home/retrofw/.temper/save_states/%s_%d.svs", base, slot);
		if (stat(path, &st) == 0 && st.st_size > 0) {
			if (out_mtime) *out_mtime = st.st_mtime;
			return true;
		}
	}
	return false;
}

static void refresh_slot_preview(QamApp *app, bool force) {
	if (!force && app->thumb_loaded_slot == app->state_slot) return;
	app->thumb_loaded_slot = app->state_slot;
	app->thumb_exists = false;
	app->thumb_has_img = false;
	snprintf(app->thumb_meta, sizeof(app->thumb_meta), "EMPTY SLOT");

	if (!app->session.active) return;

	char tpath[384];
	get_slot_thumb_path(app, app->state_slot, tpath, sizeof(tpath));
	struct stat st;
	if (stat(tpath, &st) == 0 && st.st_size == (off_t)(THUMB_W * THUMB_H * 2)) {
		FILE *f = fopen(tpath, "rb");
		if (f) {
			if (fread(app->thumb_buf, 2, THUMB_W * THUMB_H, f) == (THUMB_W * THUMB_H)) {
				app->thumb_exists = true;
				app->thumb_has_img = true;
				struct tm *tmv = localtime(&st.st_mtime);
				if (tmv)
					snprintf(app->thumb_meta, sizeof(app->thumb_meta), "SAVED  %02d:%02d", tmv->tm_hour, tmv->tm_min);
				else
					snprintf(app->thumb_meta, sizeof(app->thumb_meta), "SAVED");
			}
			fclose(f);
		}
	}
	if (!app->thumb_exists) {
		time_t mt = 0;
		if (probe_native_slot_exists(app, app->state_slot, &mt)) {
			app->thumb_exists = true;
			app->thumb_has_img = false;
			snprintf(app->thumb_meta, sizeof(app->thumb_meta),
			         app->state_slot == RESUME_SLOT ? "AUTO SNAPSHOT" : "IN-EMU STATE");
		}
	}
}

static bool capture_slot_thumb(QamApp *app, int slot) {
#ifdef RS97_HOST_TEST
	(void)app; (void)slot;
	return true;
#else
	int fb = open("/dev/fb0", O_RDONLY);
	if (fb < 0) return false;
	struct fb_var_screeninfo vinfo;
	struct fb_fix_screeninfo finfo;
	if (ioctl(fb, FBIOGET_VSCREENINFO, &vinfo) < 0 ||
	    ioctl(fb, FBIOGET_FSCREENINFO, &finfo) < 0) {
		close(fb);
		return false;
	}
	int w = (int)vinfo.xres;
	int h = (int)vinfo.yres;
	int bpp = (int)vinfo.bits_per_pixel;
	int stride = (int)finfo.line_length;
	if (w <= 0 || h <= 0 || (bpp != 16 && bpp != 32)) {
		close(fb);
		return false;
	}
	uint8_t *map = mmap(NULL, finfo.smem_len, PROT_READ, MAP_SHARED, fb, 0);
	if (map == MAP_FAILED) {
		close(fb);
		return false;
	}
	const uint8_t *base = map + (size_t)vinfo.yoffset * (size_t)stride;

	uint16_t tmp[THUMB_W * THUMB_H];
	for (int ty = 0; ty < THUMB_H; ty++) {
		int sy = (ty * h) / THUMB_H;
		if (sy >= h) sy = h - 1;
		const uint8_t *row = base + (size_t)sy * (size_t)stride;
		for (int tx = 0; tx < THUMB_W; tx++) {
			int sx = (tx * w) / THUMB_W;
			if (sx >= w) sx = w - 1;
			uint16_t px;
			if (bpp == 16) {
				px = ((const uint16_t *)row)[sx];
			} else {
				uint32_t c = ((const uint32_t *)row)[sx];
				px = RGB565((c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF);
			}
			/* Avoid 0x0000 color-key transparency on FG0 */
			if (px == 0x0000) px = RGB565(8, 8, 8);
			tmp[ty * THUMB_W + tx] = px;
		}
	}
	munmap(map, finfo.smem_len);
	close(fb);

	mkdir(THUMBS_DIR, 0755);
	char tpath[384];
	get_slot_thumb_path(app, slot, tpath, sizeof(tpath));
	FILE *out = fopen(tpath, "wb");
	if (!out) return false;
	fwrite(tmp, 2, THUMB_W * THUMB_H, out);
	fflush(out);
	fsync(fileno(out));
	fclose(out);

	memcpy(app->thumb_buf, tmp, sizeof(tmp));
	app->thumb_loaded_slot = slot;
	app->thumb_exists = true;
	app->thumb_has_img = true;
	snprintf(app->thumb_meta, sizeof(app->thumb_meta), "JUST SAVED");
	return true;
#endif
}

static void close_menu(QamApp *app);

static void send_state_cmd(QamApp *app, bool is_load, int slot) {
	if (!app->session.active || app->session.pid <= 1) return;
	if (!is_load) {
		capture_slot_thumb(app, slot);
	}
	FILE *f = fopen(STATE_CMD_PATH, "w");
	if (f) {
		fprintf(f, "%s %d\n", is_load ? "LOAD" : "SAVE", slot);
		fflush(f);
		fclose(f);
	}
	pid_t leaf = resolve_leaf_pid(app->session.pid);
	kill(leaf, SIGUSR2);
	char msg[48];
	if (slot == RESUME_SLOT)
		snprintf(msg, sizeof(msg), "%s Auto State...", is_load ? "Loading" : "Saving");
	else
		snprintf(msg, sizeof(msg), "%s Slot %d...", is_load ? "Loading" : "Saving", slot);
	show_toast(app, msg, 1800);
	close_menu(app);
}

/* =========================================================================
 * Menu Item List & Rendering
 * ========================================================================= */

static void rebuild_menu_items(QamApp *app) {
	int n = 0;
	app->menu_items[n++] = ITEM_BRIGHTNESS;
	app->menu_items[n++] = ITEM_NIGHT_TINT;
	app->menu_items[n++] = ITEM_HUD_MODE;
	if (app->hud_mode != HUD_OFF)
		app->menu_items[n++] = ITEM_HUD_POS;
	app->menu_items[n++] = ITEM_CPU_CLOCK;
	app->menu_items[n++] = ITEM_SCALING;
	app->menu_items[n++] = ITEM_IPU_FILTER;
	app->menu_items[n++] = ITEM_OVERLAY;
	if (app->session.active) {
		app->menu_items[n++] = ITEM_SAVE_STATE;
		app->menu_items[n++] = ITEM_LOAD_STATE;
	}
	app->menu_items[n++] = ITEM_SCREENSHOT;
	app->menu_items[n++] = ITEM_SAVE_POWEROFF;
	if (app->session.active)
		app->menu_items[n++] = ITEM_QUIT_GAME;
	app->menu_item_count = n;
	if (app->selected >= n) app->selected = n - 1;
	if (app->selected < 0) app->selected = 0;
}

static void render_display_overlay(QamApp *app) {
	bool night = (app->night_warmth > 0);
	if (night) {
		for (int i = 0; i < OSD_W * OSD_H; i++)
			app->shadow[i] = COL_NIGHT_AMB;
	}

	if (app->ovl_mode == OVL_OFF) return;

	uint16_t dark = night ? COL_NIGHT_GRID : COL_SCAN_SUB;

	switch (app->ovl_mode) {
	case OVL_CRT_LIGHT:
	case OVL_CRT_STRONG: {
		uint16_t col = night ? COL_NIGHT_GRID :
		               (app->ovl_mode == OVL_CRT_STRONG ? COL_SCAN_STR : COL_SCAN_SUB);
		for (int y = 1; y < OSD_H; y += 2) {
			uint16_t *dst = &app->shadow[y * OSD_W];
			for (int x = 0; x < OSD_W; x++) dst[x] = col;
		}
		break;
	}
	case OVL_CRT_GRILLE: {
		/* Trinitron Aperture Grille: horizontal scanlines + subtle 3-px RGB phosphor columns */
		static const uint16_t rgb_triad[3] = {COL_GRILLE_R, COL_GRILLE_G, COL_GRILLE_B};
		for (int y = 0; y < OSD_H; y++) {
			uint16_t *dst = &app->shadow[y * OSD_W];
			if (y & 1) {
				for (int x = 0; x < OSD_W; x++) dst[x] = dark;
			} else if (!night) {
				for (int x = 0; x < OSD_W; x++) dst[x] = rgb_triad[x % 3];
			} else {
				/* Keep subtle vertical grille over warm night tint */
				for (int x = 2; x < OSD_W; x += 3) dst[x] = COL_NIGHT_GRID;
			}
		}
		break;
	}
	case OVL_GBC_LCD: {
		/* Authentic backlit GBC dot-matrix grid (160x144 -> 320x480: 2px horiz x 3px vert cells) */
		uint16_t gcol = night ? COL_NIGHT_GRID : COL_GBC_GRID;
		for (int y = 0; y < OSD_H; y++) {
			uint16_t *dst = &app->shadow[y * OSD_W];
			if ((y % 3) == 2) {
				for (int x = 0; x < OSD_W; x++) dst[x] = gcol;
			} else {
				for (int x = 1; x < OSD_W; x += 2) dst[x] = gcol;
			}
		}
		break;
	}
	case OVL_GBA_LCD: {
		/* Fine GBA TFT matrix (240x160 -> 320x480: exact 3px vert rows + 4px subtle horiz grid) */
		uint16_t gcol = night ? COL_NIGHT_GRID : COL_GBA_GRID;
		for (int y = 0; y < OSD_H; y++) {
			uint16_t *dst = &app->shadow[y * OSD_W];
			if ((y % 3) == 2) {
				for (int x = 0; x < OSD_W; x++) dst[x] = gcol;
			} else {
				for (int x = 3; x < OSD_W; x += 4) dst[x] = gcol;
			}
		}
		break;
	}
	default:
		break;
	}
}

static void render_perf_hud(QamApp *app) {
	if (app->hud_mode == HUD_OFF) return;

	uint16_t fps_col = (app->cur_fps >= 55) ? COL_GREEN :
	                   (app->cur_fps >= 30) ? COL_AMBER : COL_RED;
	if (app->cur_fps == 0) fps_col = COL_MUTED;

	if (app->hud_mode == HUD_FPS) {
		char buf[16];
		if (app->cur_fps > 0)
			snprintf(buf, sizeof(buf), "%2d FPS", app->cur_fps);
		else
			snprintf(buf, sizeof(buf), "-- FPS");

		int pw = (int)strlen(buf) * 8 + 12;
		int ph = 24; /* 12 physical square px tall */
		int px = 4, py = 6;
		if (app->hud_pos == HUD_TR || app->hud_pos == HUD_BR) px = OSD_W - pw - 4;
		if (app->hud_pos == HUD_BL || app->hud_pos == HUD_BR) py = OSD_H - ph - 6;

		fill_rect(app, px, py, pw, ph, COL_PILL_BG);
		draw_rect_outline(app, px, py, pw, ph, COL_BORDER);
		draw_text(app, px + 6, py + 4, buf, fps_col, 0);
		return;
	}

	/* HUD_FULL: sleek 2-row telemetry card (FPS / CPU / AUX / GC200 + RAM / MHz / Battery) */
	char fps_s[16], cpu_s[16], aux_s[16], gpu_s[16];
	char ram_s[32], mhz_s[16], bat_s[16];

	if (app->cur_fps > 0)
		snprintf(fps_s, sizeof(fps_s), "%2dFPS", app->cur_fps);
	else
		snprintf(fps_s, sizeof(fps_s), "--FPS");
	snprintf(cpu_s, sizeof(cpu_s), "CPU:%d%%", app->cur_cpu_pct);
	snprintf(aux_s, sizeof(aux_s), "AUX:%d%%", app->cur_aux_pct);
	snprintf(gpu_s, sizeof(gpu_s), "GPU:%d%%", app->cur_gpu_pct);

	if (app->ram_total_mb > 0)
		snprintf(ram_s, sizeof(ram_s), "RAM:%d/%dM(%d%%)", app->ram_used_mb, app->ram_total_mb, app->ram_pct);
	else
		snprintf(ram_s, sizeof(ram_s), "RAM:--");
	snprintf(mhz_s, sizeof(mhz_s), "%dMHz", app->cur_mhz);
	if (app->batt_pct < 0)
		snprintf(bat_s, sizeof(bat_s), "CHG");
	else
		snprintf(bat_s, sizeof(bat_s), "%d%%", app->batt_pct);

	int len1 = (int)(strlen(fps_s) + 1 + strlen(cpu_s) + 1 + strlen(aux_s) + 1 + strlen(gpu_s));
	int len2 = (int)(strlen(ram_s) + 1 + strlen(mhz_s) + 1 + strlen(bat_s));
	int max_chars = (len1 > len2) ? len1 : len2;
	int pw = max_chars * 8 + 12;
	if (pw > OSD_W - 8) pw = OSD_W - 8;
	int ph = 44; /* 22 physical square px tall */
	int px = 4, py = 6;
	if (app->hud_pos == HUD_TR || app->hud_pos == HUD_BR) px = OSD_W - pw - 4;
	if (app->hud_pos == HUD_BL || app->hud_pos == HUD_BR) py = OSD_H - ph - 6;

	fill_rect(app, px, py, pw, ph, COL_PILL_BG);
	draw_rect_outline(app, px, py, pw, ph, COL_BORDER);

	uint16_t cpu_col = (app->cur_cpu_pct >= 95) ? COL_RED :
	                   (app->cur_cpu_pct >= 85) ? COL_AMBER : COL_TEXT;
	uint16_t aux_col = !app->cur_aux_active ? COL_MUTED :
	                   (app->cur_aux_pct >= 95) ? COL_RED :
	                   (app->cur_aux_pct >= 85) ? COL_AMBER : COL_ACCENT;
	uint16_t gpu_col = !app->cur_gpu_active ? COL_MUTED :
	                   (app->cur_gpu_pct >= 95) ? COL_RED :
	                   (app->cur_gpu_pct >= 85) ? COL_AMBER : COL_GREEN;
	uint16_t ram_col = (app->ram_pct >= 90) ? COL_RED :
	                   (app->ram_pct >= 75) ? COL_AMBER : COL_TEXT;
	uint16_t bat_col = (app->batt_pct < 0) ? COL_ACCENT :
	                   (app->batt_pct <= 15) ? COL_RED :
	                   (app->batt_pct <= 30) ? COL_AMBER : COL_GREEN;

	/* Row 1: FPS CPU AUX GPU */
	int cx = px + 6;
	int r1y = py + 4;
	draw_text(app, cx, r1y, fps_s, fps_col, 0);
	cx += ((int)strlen(fps_s) + 1) * 8;
	draw_text(app, cx, r1y, cpu_s, cpu_col, 0);
	cx += ((int)strlen(cpu_s) + 1) * 8;
	draw_text(app, cx, r1y, aux_s, aux_col, 0);
	cx += ((int)strlen(aux_s) + 1) * 8;
	draw_text(app, cx, r1y, gpu_s, gpu_col, 0);

	/* Row 2: RAM  MHz  BAT (right-aligned MHz + BAT for crisp balance) */
	int r2y = py + 24;
	draw_text(app, px + 6, r2y, ram_s, ram_col, 0);
	int rx = px + pw - 6;
	draw_text_right(app, rx, r2y, bat_s, bat_col);
	rx -= ((int)strlen(bat_s) + 1) * 8;
	draw_text_right(app, rx, r2y, mhz_s, COL_MUTED);
}

static void render_toast(QamApp *app) {
	if (!app->toast_msg[0] || now_ms() >= app->toast_until_ms) {
		app->toast_msg[0] = '\0';
		return;
	}
	int len = (int)strlen(app->toast_msg);
	int pw = len * 8 + 20;
	if (pw > OSD_W - 16) pw = OSD_W - 16;
	int ph = 28;
	int px = (OSD_W - pw) / 2;
	int py = OSD_H - ph - 16;
	/* Avoid overlapping bottom HUD */
	if (app->hud_mode != HUD_OFF && (app->hud_pos == HUD_BL || app->hud_pos == HUD_BR))
		py = 14;

	fill_rect(app, px, py, pw, ph, COL_HEADER);
	draw_rect_outline(app, px, py, pw, ph, COL_ACCENT);
	draw_text_center(app, OSD_W / 2, py + 6, app->toast_msg, COL_TEXT);
}

static void render_modal(QamApp *app) {
	int mw = 276;
	int mh = 84;
	int mx = (OSD_W - mw) / 2;
	int my = (OSD_H - mh) / 2;
	fill_rect(app, mx, my, mw, mh, COL_BG);
	draw_rect_outline(app, mx, my, mw, mh, COL_ACCENT);
	fill_rect(app, mx + 2, my + 2, mw - 4, 4, COL_ACCENT);
	draw_text_center(app, OSD_W / 2, my + 22, app->modal_line1, COL_TEXT);
	if (app->modal_line2[0])
		draw_text_center(app, OSD_W / 2, my + 48, app->modal_line2, COL_MUTED);
}

static void draw_slider(QamApp *app, int x, int y, int w, int pct, uint16_t fill_col) {
	if (pct < 0) pct = 0;
	if (pct > 100) pct = 100;
	fill_rect(app, x, y + 4, w, 8, COL_BAR_BG);
	int fw = (w * pct) / 100;
	if (fw > 0) fill_rect(app, x, y + 4, fw, 8, fill_col);
	/* Crisp knob marker */
	int kx = x + fw - 2;
	if (kx < x) kx = x;
	if (kx > x + w - 4) kx = x + w - 4;
	fill_rect(app, kx, y + 1, 4, 14, COL_TEXT);
}

static void render_slot_preview_card(QamApp *app, int menu_py, int header_h, bool is_load) {
	/* Float a sleek preview card centered cleanly between header (y=42) and Save State row (y>=244) */
	const int cw = 148;
	const int ch = 194; /* 22 header + 156 (104x78 exact 4:3 square-px) thumb + 16 status bar */
	const int cx = (OSD_W - cw) / 2;
	const int cy = menu_py + header_h + 4;
	uint16_t border_col = app->thumb_exists ? (is_load ? COL_ACCENT : COL_AMBER) : COL_GREEN;

	fill_rect(app, cx, cy, cw, ch, COL_HEADER);
	draw_rect_outline(app, cx, cy, cw, ch, border_col);
	fill_rect(app, cx + 2, cy + 2, cw - 4, 20, COL_BG);

	char hdr[24];
	if (app->state_slot == RESUME_SLOT)
		snprintf(hdr, sizeof(hdr), "AUTO %s", app->thumb_exists ? "(SAVED)" : "(EMPTY)");
	else
		snprintf(hdr, sizeof(hdr), "SLOT %d %s", app->state_slot,
		         app->thumb_exists ? "(SAVED)" : "(EMPTY)");
	draw_text_center(app, cx + cw / 2, cy + 4, hdr, border_col);

	/* 104x156 native = 104x78 exact 4:3 visual square-pixel thumbnail area */
	const int tx = cx + (cw - THUMB_W) / 2;
	const int ty = cy + 24;
	draw_rect_outline(app, tx - 2, ty - 2, THUMB_W + 4, THUMB_H * 2 + 4, COL_BORDER);

	if (app->thumb_has_img) {
		for (int y = 0; y < THUMB_H; y++) {
			const uint16_t *src = &app->thumb_buf[y * THUMB_W];
			int py0 = ty + y * 2;
			int py1 = py0 + 1;
			if (py0 >= 0 && py0 < OSD_H)
				memcpy(&app->shadow[py0 * OSD_W + tx], src, THUMB_W * 2);
			if (py1 >= 0 && py1 < OSD_H)
				memcpy(&app->shadow[py1 * OSD_W + tx], src, THUMB_W * 2);
		}
	} else if (app->thumb_exists) {
		fill_rect(app, tx, ty, THUMB_W, THUMB_H * 2, COL_BG);
		draw_text_center(app, cx + cw / 2, ty + 52,
		                 app->state_slot == RESUME_SLOT ? "AUTO SNAPSHOT" : "SAVED IN EMU", COL_AMBER);
		draw_text_center(app, cx + cw / 2, ty + 80,
		                 is_load ? "A: Load" : "A: Overwrite", COL_MUTED);
	} else {
		fill_rect(app, tx, ty, THUMB_W, THUMB_H * 2, COL_BG);
		draw_text_center(app, cx + cw / 2, ty + 52, "EMPTY SLOT", COL_GREEN);
		draw_text_center(app, cx + cw / 2, ty + 80,
		                 is_load ? "No save yet" : "Safe to save", COL_MUTED);
	}

	/* Bottom meta strip */
	draw_text_center(app, cx + cw / 2, ty + THUMB_H * 2 + 1, app->thumb_meta, COL_TEXT);
}

static void render_dropdown_menu(QamApp *app, int slide_y_offset) {
	rebuild_menu_items(app);

	const int px = 10;
	const int pw = OSD_W - 20; /* 300 px wide */
	const int header_h = 34;
	const int row_h = (app->menu_item_count >= 13) ? 26 : 28;
	const int footer_h = 24;
	const int pad = 6;
	const int ph = header_h + pad + app->menu_item_count * row_h + pad + footer_h;
	const int py = 8 - slide_y_offset;

	/* Drop-down glass card */
	fill_rect(app, px, py, pw, ph, COL_BG);
	fill_rect(app, px, py, pw, header_h, COL_HEADER);
	fill_rect(app, px, py + header_h - 2, pw, 2, COL_ACCENT);
	draw_rect_outline(app, px, py, pw, ph, COL_BORDER);

	/* Header: Title (left) + MHz & Battery (right) */
	const char *title = (app->session.active && app->session.title[0])
	                    ? app->session.title : "RS-97 Quick Access";
	draw_text(app, px + 8, py + 9, title, COL_TEXT, 22);

	char status[24];
	uint16_t bcol = COL_GREEN;
	if (app->batt_pct < 0) {
		snprintf(status, sizeof(status), "%dM CHG", app->cur_mhz);
		bcol = COL_ACCENT;
	} else {
		snprintf(status, sizeof(status), "%dM %d%%", app->cur_mhz, app->batt_pct);
		if (app->batt_pct <= 15) bcol = COL_RED;
		else if (app->batt_pct <= 30) bcol = COL_AMBER;
	}
	draw_text_right(app, px + pw - 8, py + 9, status, bcol);

	/* Rows */
	static const char *hud_names[] = {"OFF", "FPS", "FULL"};
	static const char *pos_names[] = {"TOP-L", "TOP-R", "BOT-L", "BOT-R"};
	static const char *ipu_names[] = {"FULL", "ASPECT", "1:1", "4:3"};
	static const char *flt_names[] = {"SMOOTH", "CRISP", "SHARP"};
	static const char *ovl_names[] = {"OFF", "CRT LIGHT", "CRT STRONG", "CRT GRILLE", "GBC LCD", "GBA LCD"};

	int ry = py + header_h + pad;
	for (int i = 0; i < app->menu_item_count; i++) {
		MenuItemId id = (MenuItemId)app->menu_items[i];
		bool sel = (i == app->selected);
		uint16_t rbg = sel ? COL_ROW_SEL : ((i & 1) ? COL_ROW_ALT : COL_BG);
		fill_rect(app, px + 4, ry, pw - 8, row_h - 2, rbg);
		if (sel) fill_rect(app, px + 4, ry, 3, row_h - 2, COL_ACCENT);

		int ty = ry + (row_h - 16) / 2;
		uint16_t lcol = sel ? COL_TEXT : COL_MUTED;
		uint16_t vcol = sel ? COL_ACCENT : COL_TEXT;
		char valbuf[32] = "";

		switch (id) {
		case ITEM_BRIGHTNESS:
			draw_text(app, px + 12, ty, "Brightness", lcol, 0);
			draw_slider(app, px + 122, ty, 120, app->brightness, COL_AMBER);
			snprintf(valbuf, sizeof(valbuf), "%3d%%", app->brightness);
			draw_text_right(app, px + pw - 10, ty, valbuf, vcol);
			break;
		case ITEM_NIGHT_TINT:
			draw_text(app, px + 12, ty, "Night Tint", lcol, 0);
			draw_slider(app, px + 122, ty, 120, app->night_warmth, COL_NIGHT_AMB);
			snprintf(valbuf, sizeof(valbuf), "%3d%%", app->night_warmth);
			draw_text_right(app, px + pw - 10, ty, valbuf,
			                app->night_warmth > 0 ? COL_AMBER : vcol);
			break;
		case ITEM_HUD_MODE:
			draw_text(app, px + 12, ty, "Perf HUD", lcol, 0);
			snprintf(valbuf, sizeof(valbuf), "< %s >", hud_names[app->hud_mode]);
			draw_text_right(app, px + pw - 10, ty, valbuf,
			                app->hud_mode != HUD_OFF ? COL_GREEN : vcol);
			break;
		case ITEM_HUD_POS:
			draw_text(app, px + 12, ty, "HUD Corner", lcol, 0);
			snprintf(valbuf, sizeof(valbuf), "< %s >", pos_names[app->hud_pos]);
			draw_text_right(app, px + pw - 10, ty, valbuf, vcol);
			break;
		case ITEM_CPU_CLOCK: {
			draw_text(app, px + 12, ty, "CPU Clock", lcol, 0);
			snprintf(valbuf, sizeof(valbuf), "< %d MHz >", app->cpu_mhz);
			uint16_t ccol = (app->cpu_mhz >= 708) ? COL_RED :
			                (app->cpu_mhz > 660)  ? COL_AMBER : vcol;
			draw_text_right(app, px + pw - 10, ty, valbuf, ccol);
			break;
		}
		case ITEM_SCALING:
			draw_text(app, px + 12, ty, "Scaling", lcol, 0);
			snprintf(valbuf, sizeof(valbuf), "< %s >", ipu_names[app->ipu_ratio & 3]);
			draw_text_right(app, px + pw - 10, ty, valbuf, vcol);
			break;
		case ITEM_IPU_FILTER:
			draw_text(app, px + 12, ty, "IPU Filter", lcol, 0);
			snprintf(valbuf, sizeof(valbuf), "< %s >", flt_names[app->ipu_filter % IPU_FLT_COUNT]);
			draw_text_right(app, px + pw - 10, ty, valbuf,
			                app->ipu_filter != IPU_FLT_SMOOTH ? COL_ACCENT : vcol);
			break;
		case ITEM_OVERLAY:
			draw_text(app, px + 12, ty, "Overlay", lcol, 0);
			snprintf(valbuf, sizeof(valbuf), "< %s >", ovl_names[app->ovl_mode % OVL_COUNT]);
			draw_text_right(app, px + pw - 10, ty, valbuf,
			                app->ovl_mode != OVL_OFF ? COL_GREEN : vcol);
			break;
		case ITEM_SAVE_STATE:
			draw_text(app, px + 12, ty, "Save State", sel ? COL_TEXT : COL_GREEN, 0);
			if (app->state_slot == RESUME_SLOT)
				snprintf(valbuf, sizeof(valbuf), "< AUTO (9) > [A]");
			else
				snprintf(valbuf, sizeof(valbuf), "< SLOT %d > [A]", app->state_slot);
			draw_text_right(app, px + pw - 10, ty, valbuf, sel ? COL_GREEN : vcol);
			break;
		case ITEM_LOAD_STATE:
			draw_text(app, px + 12, ty, "Load State", sel ? COL_TEXT : COL_ACCENT, 0);
			if (app->state_slot == RESUME_SLOT)
				snprintf(valbuf, sizeof(valbuf), "< AUTO (9) > [A]");
			else
				snprintf(valbuf, sizeof(valbuf), "< SLOT %d > [A]", app->state_slot);
			draw_text_right(app, px + pw - 10, ty, valbuf, sel ? COL_ACCENT : vcol);
			break;
		case ITEM_SCREENSHOT:
			draw_text(app, px + 12, ty, "Take Screenshot", lcol, 0);
			draw_text_right(app, px + pw - 10, ty, "[A]", vcol);
			break;
		case ITEM_SAVE_POWEROFF:
			draw_text(app, px + 12, ty,
			          app->session.active ? "Save Snapshot & Power Off" : "Power Off Handheld",
			          sel ? COL_TEXT : COL_AMBER, 0);
			draw_text_right(app, px + pw - 10, ty, "[A]", COL_AMBER);
			break;
		case ITEM_QUIT_GAME:
			draw_text(app, px + 12, ty, "Quit to GMenuNX+", sel ? COL_TEXT : COL_RED, 0);
			draw_text_right(app, px + pw - 10, ty, "[A]", COL_RED);
			break;
		default:
			break;
		}
		ry += row_h;
	}

	/* Footer bar */
	int fy = py + ph - footer_h;
	fill_rect(app, px + 2, fy, pw - 4, footer_h - 2, COL_HEADER);
	draw_text_center(app, OSD_W / 2, fy + 4, "U/D:Nav  L/R:Set  A:Run  LED/B:Hide", COL_MUTED);

	/* Live Slot Thumbnail Preview Card when Save State or Load State is highlighted */
	if (slide_y_offset == 0 && app->session.active &&
	    app->selected >= 0 && app->selected < app->menu_item_count) {
		MenuItemId sel_id = (MenuItemId)app->menu_items[app->selected];
		if (sel_id == ITEM_SAVE_STATE || sel_id == ITEM_LOAD_STATE) {
			refresh_slot_preview(app, false);
			render_slot_preview_card(app, py, header_h, sel_id == ITEM_LOAD_STATE);
		}
	}
}

static void render_frame(QamApp *app, int slide_offset) {
	memset(app->shadow, 0x00, sizeof(app->shadow));

	bool has_toast = (app->toast_msg[0] && now_ms() < app->toast_until_ms);
	bool has_fx = (app->ovl_mode != OVL_OFF || app->night_warmth > 0);
	bool need_osd = app->modal_active || app->menu_open ||
	                app->hud_mode != HUD_OFF || has_fx || has_toast;

	if (!need_osd) {
		osd_set_hw_state(app, false, false, 0xFF);
		return;
	}

	if (app->modal_active) {
		render_modal(app);
		osd_blit_full(app);
		osd_set_hw_state(app, true, true, 0xEC);
		return;
	}

	if (app->menu_open) {
		render_dropdown_menu(app, slide_offset);
		if (has_toast) render_toast(app);
		osd_blit_full(app);
		osd_set_hw_state(app, true, true, 0xE4); /* Sleek ~89% translucent glass */
	} else {
		/* Background overlays: Night Tint + CRT/LCD Grid + Perf HUD + Toasts */
		render_display_overlay(app);
		render_perf_hud(app);
		if (has_toast) render_toast(app);
		osd_blit_full(app);

		uint8_t alpha = 0xD8;
		if (app->night_warmth > 0) {
			/* Gentle 5%..30% amber warmth (14..76 out of 255) so dark scenes stay rich */
			int a = 14 + (app->night_warmth * 62) / 100;
			if (app->ovl_mode == OVL_CRT_STRONG && a < 0x48) a = 0x48;
			alpha = (uint8_t)a;
		} else {
			switch (app->ovl_mode) {
			case OVL_CRT_LIGHT:  alpha = 0x58; break;
			case OVL_CRT_STRONG: alpha = 0x9C; break;
			case OVL_CRT_GRILLE: alpha = 0x5A; break;
			case OVL_GBC_LCD:    alpha = 0x5C; break;
			case OVL_GBA_LCD:    alpha = 0x52; break;
			default:             alpha = 0xD8; break;
			}
		}
		osd_set_hw_state(app, true, true, alpha);
	}
}

/* =========================================================================
 * Snapshot & Power-Off Flow (OnionOS / Steam Deck Instant Resume)
 * ========================================================================= */

static void resume_trace(const char *fmt, ...) {
	FILE *f = fopen("/home/retrofw/.resume_debug.log", "a");
	if (!f) return;
	fprintf(f, "[qamd %lld] ", (long long)time(NULL));
	va_list ap;
	va_start(ap, fmt);
	vfprintf(f, fmt, ap);
	va_end(ap);
	fputc('\n', f);
	fflush(f);
	fsync(fileno(f));
	fclose(f);
}

/* Finalize GMenuNX+ PlayStats session.tmp with exact monotonic uptime before power-off
 * so powered-off wall-clock time is NEVER added to game playtime on next boot. */
static void finalize_playstats_session(void) {
	const char *gmenu_home = getenv("GMENUNX_HOME");
	if (!gmenu_home || !gmenu_home[0]) gmenu_home = "/home/retrofw/apps/gmenu2x";
	char spath[256], tpath[272];
	snprintf(spath, sizeof(spath), "%s/session.tmp", gmenu_home);
	snprintf(tpath, sizeof(tpath), "%s/session.tmp.new", gmenu_home);

	FILE *f = fopen(spath, "r");
	if (!f) return;
	char line[1024] = "";
	if (!fgets(line, sizeof(line), f)) {
		fclose(f);
		return;
	}
	fclose(f);
	trim_crlf(line);
	if (!line[0] || strncmp(line, "CLOSED\t", 7) == 0) return;

	/* Parse tab-separated columns: startUp, startEpoch, key, title [, bootId [, isResume]] */
	char *cols[6] = {NULL, NULL, NULL, NULL, NULL, NULL};
	int ncols = 0;
	char *p = line;
	while (ncols < 6 && p) {
		cols[ncols++] = p;
		char *tab = strchr(p, '\t');
		if (tab) {
			*tab = '\0';
			p = tab + 1;
		} else {
			break;
		}
	}
	if (ncols < 4 || !cols[2][0]) return;

	unsigned long long start_up = strtoull(cols[0], NULL, 10);
	const char *key = cols[2];
	const char *title = cols[3];
	const char *sess_boot = (ncols >= 5) ? cols[4] : "";
	int is_resume = (ncols >= 6) ? atoi(cols[5]) : 0;

	/* Verify boot_id if present so a stale cross-boot file is never finalized */
	if (sess_boot[0]) {
		FILE *bf = fopen("/proc/sys/kernel/random/boot_id", "r");
		if (bf) {
			char cur_boot[64] = "";
			if (fgets(cur_boot, sizeof(cur_boot), bf)) trim_crlf(cur_boot);
			fclose(bf);
			if (cur_boot[0] && strcmp(cur_boot, sess_boot) != 0) {
				resume_trace("finalize_playstats: boot_id mismatch, unlinking stale session.tmp");
				unlink(spath);
				return;
			}
		}
	}

	double up_now = 0.0;
	FILE *uf = fopen("/proc/uptime", "r");
	if (uf) {
		if (fscanf(uf, "%lf", &up_now) != 1) up_now = 0.0;
		fclose(uf);
	}

	unsigned long long elapsed = 0;
	if (up_now > 0.0 && start_up > 0 && (unsigned long long)up_now >= start_up) {
		unsigned long long diff = (unsigned long long)up_now - start_up;
		if (diff <= 86400ULL) elapsed = diff;
	}

	FILE *out = fopen(tpath, "w");
	if (!out) return;
	fprintf(out, "CLOSED\t%llu\t%s\t%s\t%lld\t%d\n",
	        elapsed, key, title, (long long)time(NULL), is_resume ? 1 : 0);
	fflush(out);
	fsync(fileno(out));
	fclose(out);
	if (rename(tpath, spath) == 0) {
		resume_trace("finalize_playstats: CLOSED elapsed=%llus is_resume=%d title=%s", elapsed, is_resume, title);
	} else {
		unlink(tpath);
	}
}

static bool persist_resume_ticket(const QamApp *app, bool snap_acked) {
	FILE *in = fopen(ACTIVE_SESSION_PATH, "r");
	if (!in) {
		resume_trace("persist_resume_ticket: open(%s) failed errno=%d", ACTIVE_SESSION_PATH, errno);
		return false;
	}
	FILE *out = fopen(RESUME_SESSION_TMP, "w");
	if (!out) {
		resume_trace("persist_resume_ticket: open(%s) failed errno=%d", RESUME_SESSION_TMP, errno);
		fclose(in);
		return false;
	}
	char line[640];
	while (fgets(line, sizeof(line), in)) {
		if (strncmp(line, "PID=", 4) == 0) continue;
		fputs(line, out);
	}
	fclose(in);
	fprintf(out, "AUTO_RESUME=1\n");
	fprintf(out, "SNAP_ACK=%d\n", snap_acked ? 1 : 0);
	fprintf(out, "SAVED_AT=%lld\n", (long long)time(NULL));
	fflush(out);
	fsync(fileno(out));
	fclose(out);
	if (rename(RESUME_SESSION_TMP, RESUME_SESSION_PATH) != 0) {
		resume_trace("persist_resume_ticket: rename failed errno=%d", errno);
		return false;
	}
	resume_trace("persist_resume_ticket: OK snap_acked=%d title=%s", snap_acked ? 1 : 0, app->session.title);
	return true;
}

static void perform_snapshot_poweroff(QamApp *app) {
	refresh_active_session(app);
	resume_trace("poweroff start: active=%d pid=%d title=%s", app->session.active ? 1 : 0, (int)app->session.pid, app->session.title);

	/* Prevent /usr/bin/retrofw respawned gmenunx from consuming .resume_session during shutdown! */
	int sfd = open("/tmp/rs97_shutting_down", O_CREAT | O_WRONLY | O_TRUNC, 0644);
	if (sfd >= 0) close(sfd);

	/* Release input grab while app exits cleanly */
	if (app->grabbed && app->ev_fd >= 0) {
		ioctl(app->ev_fd, EVIOCGRAB, 0);
		app->grabbed = false;
	}
	app->menu_open = false;

	if (app->session.active && app->session.pid > 1) {
		/* Capture live game frame thumbnail for AUTO (9) before signaling app to exit */
		capture_slot_thumb(app, RESUME_SLOT);

		/* Persist ticket BEFORE signaling app so no shutdown race can lose it */
		persist_resume_ticket(app, false);

		app->modal_active = true;
		snprintf(app->modal_line1, sizeof(app->modal_line1), "Saving game snapshot...");
		snprintf(app->modal_line2, sizeof(app->modal_line2), "%.30s",
		         app->session.title[0] ? app->session.title : "Active Game");
		render_frame(app, 0);

		pid_t leaf = resolve_leaf_pid(app->session.pid);
		resume_trace("sending SIGUSR1 leaf=%d parent=%d", (int)leaf, (int)app->session.pid);
		/* Signal the emulator/app to save auto-resume state & exit cleanly */
		kill(leaf, SIGUSR1);
		if (leaf != app->session.pid)
			kill(app->session.pid, SIGUSR1);

		/* Wait up to 4.0 seconds for clean save & exit */
		bool exited = false;
		for (int i = 0; i < 80; i++) {
			if (!pid_is_alive(leaf) && !pid_is_alive(app->session.pid)) {
				exited = true;
				break;
			}
			usleep(50000);
		}
		resume_trace("wait done exited=%d", exited ? 1 : 0);

		/* If unmodified legacy app ignored SIGUSR1, send SIGTERM politely */
		if (!exited) {
			kill(leaf, SIGTERM);
			if (leaf != app->session.pid) kill(app->session.pid, SIGTERM);
			for (int i = 0; i < 30; i++) {
				if (!pid_is_alive(leaf) && !pid_is_alive(app->session.pid))
					break;
				usleep(50000);
			}
		}

		persist_resume_ticket(app, exited);
		finalize_playstats_session();
		unlink(ACTIVE_SESSION_PATH);
	} else {
		/* Powering off from GMenuNX+ -> clear any old resume ticket */
		resume_trace("poweroff from menu (no active session) -> unlinking resume ticket");
		unlink(RESUME_SESSION_PATH);
		app->modal_active = true;
		snprintf(app->modal_line1, sizeof(app->modal_line1), "Powering off...");
		app->modal_line2[0] = '\0';
		render_frame(app, 0);
	}

	snprintf(app->modal_line1, sizeof(app->modal_line1), "Syncing SD & Powering Off...");
	app->modal_line2[0] = '\0';
	render_frame(app, 0);

	sync();
	usleep(250000);
#ifndef RS97_HOST_TEST
	{
		int mfd = open("/dev/mixer", O_RDWR);
		if (mfd >= 0) {
			int vol = 0;
			ioctl(mfd, SOUND_MIXER_WRITE_VOLUME, &vol);
			close(mfd);
		}
	}
	int rc = system("/sbin/poweroff");
	(void)rc;
#endif
	g_running = 0;
}

static void perform_quit_game(QamApp *app) {
	refresh_active_session(app);
	if (!app->session.active || app->session.pid <= 1) return;

	if (app->grabbed && app->ev_fd >= 0) {
		ioctl(app->ev_fd, EVIOCGRAB, 0);
		app->grabbed = false;
	}
	app->menu_open = false;
	show_toast(app, "Returning to GMenuNX+...", 1500);
	render_frame(app, 0);

	pid_t leaf = resolve_leaf_pid(app->session.pid);
	kill(leaf, SIGTERM);
	if (leaf != app->session.pid) kill(app->session.pid, SIGTERM);

	for (int i = 0; i < 40; i++) {
		if (!pid_is_alive(leaf) && !pid_is_alive(app->session.pid)) break;
		usleep(50000);
	}
	if (pid_is_alive(leaf)) kill(leaf, SIGKILL);
	if (pid_is_alive(app->session.pid)) kill(app->session.pid, SIGKILL);
	unlink(ACTIVE_SESSION_PATH);
}

/* =========================================================================
 * Menu Open / Close & Input Handling
 * ========================================================================= */

static void open_menu(QamApp *app) {
	if (app->menu_open) return;
	refresh_active_session(app);
	app->thumb_loaded_slot = -1;
	app->brightness = hw_get_backlight();
	if (app->brightness > 0) app->saved_bright = app->brightness;
	app->cpu_mhz = hw_get_clock_mhz();
	app->batt_pct = hw_sample_battery(app);
	sample_telemetry(app);

	if (app->ev_fd >= 0 && !app->grabbed) {
		if (ioctl(app->ev_fd, EVIOCGRAB, 1) == 0)
			app->grabbed = true;
	}
	app->menu_open = true;

	/* Crisp 5-step slide-down animation (~65 ms) */
	static const int steps[] = {160, 100, 50, 18, 0};
	for (int i = 0; i < 5; i++) {
		render_frame(app, steps[i]);
		if (steps[i] > 0) usleep(14000);
	}
}

static void close_menu(QamApp *app) {
	if (!app->menu_open) return;
	static const int steps[] = {24, 72, 140};
	for (int i = 0; i < 3; i++) {
		render_frame(app, steps[i]);
		usleep(12000);
	}
	app->menu_open = false;
	if (app->ev_fd >= 0 && app->grabbed) {
		ioctl(app->ev_fd, EVIOCGRAB, 0);
		app->grabbed = false;
	}
	qam_save_conf(app);
	render_frame(app, 0);
}

static void adjust_selected(QamApp *app, int dir) {
	if (app->selected < 0 || app->selected >= app->menu_item_count) return;
	MenuItemId id = (MenuItemId)app->menu_items[app->selected];

	static const int clocks[] = {420, 528, 600, 624, 648, 660, 672, 684, 702, 720, 744, 768, 792, 816};
	const int nclocks = (int)(sizeof(clocks) / sizeof(clocks[0]));

	switch (id) {
	case ITEM_BRIGHTNESS: {
		int nb = app->brightness + dir * 5;
		if (app->brightness == 0 && dir > 0) nb = 5;
		else if (app->brightness == 1 && dir > 0) nb = 5;
		else if (app->brightness <= 5 && dir < 0) nb = (app->brightness > 1) ? 1 : 0;
		if (nb < 0) nb = 0;
		if (nb > 100) nb = 100;
		app->brightness = nb;
		if (nb > 0) app->saved_bright = nb;
		hw_set_backlight(nb);
		break;
	}
	case ITEM_NIGHT_TINT: {
		int nw = app->night_warmth + dir * 10;
		if (nw < 0) nw = 0;
		if (nw > 100) nw = 100;
		app->night_warmth = nw;
		if (nw > 0) app->saved_warmth = nw;
		break;
	}
	case ITEM_HUD_MODE: {
		int m = ((int)app->hud_mode + dir + 3) % 3;
		app->hud_mode = (HudMode)m;
		rebuild_menu_items(app);
		break;
	}
	case ITEM_HUD_POS: {
		int p = ((int)app->hud_pos + dir + 4) % 4;
		app->hud_pos = (HudPos)p;
		break;
	}
	case ITEM_CPU_CLOCK: {
		int idx = nclocks - 1;
		for (int i = 0; i < nclocks; i++) {
			if (app->cpu_mhz <= clocks[i]) { idx = i; break; }
		}
		idx += dir;
		if (idx < 0) idx = 0;
		if (idx >= nclocks) idx = nclocks - 1;
		app->cpu_mhz = clocks[idx];
		app->cur_mhz = app->cpu_mhz;
		hw_set_clock_mhz(app->cpu_mhz);
		break;
	}
	case ITEM_SCALING: {
		uint32_t nr = (uint32_t)((app->ipu_ratio + dir + 4) % 4);
		app->ipu_ratio = (int)nr;
#ifndef RS97_HOST_TEST
		if (app->osd_fd >= 0)
			ioctl(app->osd_fd, JZ_OSD0_IOC_SET_IPU_RATIO, &nr);
#endif
		break;
	}
	case ITEM_IPU_FILTER: {
		uint32_t nf = (uint32_t)(((int)app->ipu_filter + dir + IPU_FLT_COUNT) % IPU_FLT_COUNT);
		app->ipu_filter = (IpuFilterMode)nf;
#ifndef RS97_HOST_TEST
		if (app->osd_fd >= 0)
			ioctl(app->osd_fd, JZ_OSD0_IOC_SET_IPU_FILTER, &nf);
#endif
		break;
	}
	case ITEM_OVERLAY: {
		int o = ((int)app->ovl_mode + dir + OVL_COUNT) % OVL_COUNT;
		app->ovl_mode = (OverlayMode)o;
		break;
	}
	case ITEM_SAVE_STATE:
	case ITEM_LOAD_STATE: {
		app->state_slot = (app->state_slot + dir + STATE_SLOTS) % STATE_SLOTS;
		refresh_slot_preview(app, true);
		break;
	}
	default:
		break;
	}
	render_frame(app, 0);
}

static void activate_selected(QamApp *app) {
	if (app->selected < 0 || app->selected >= app->menu_item_count) return;
	MenuItemId id = (MenuItemId)app->menu_items[app->selected];

	switch (id) {
	case ITEM_BRIGHTNESS:
		if (app->brightness > 0) {
			app->saved_bright = app->brightness;
			app->brightness = 0;
		} else {
			app->brightness = app->saved_bright > 0 ? app->saved_bright : 60;
		}
		hw_set_backlight(app->brightness);
		render_frame(app, 0);
		break;
	case ITEM_NIGHT_TINT:
		if (app->night_warmth > 0) {
			app->saved_warmth = app->night_warmth;
			app->night_warmth = 0;
		} else {
			app->night_warmth = app->saved_warmth > 0 ? app->saved_warmth : 50;
		}
		render_frame(app, 0);
		break;
	case ITEM_HUD_MODE:
	case ITEM_HUD_POS:
	case ITEM_SCALING:
	case ITEM_IPU_FILTER:
	case ITEM_OVERLAY:
		adjust_selected(app, +1);
		break;
	case ITEM_SAVE_STATE:
		send_state_cmd(app, false, app->state_slot);
		break;
	case ITEM_LOAD_STATE:
		send_state_cmd(app, true, app->state_slot);
		break;
	case ITEM_SCREENSHOT:
		/* Temporarily hide OSD0 so screenshot only captures clean game frame */
		osd_set_hw_state(app, false, false, 0xFF);
		usleep(20000);
		capture_screenshot(app);
		close_menu(app);
		break;
	case ITEM_SAVE_POWEROFF:
		perform_snapshot_poweroff(app);
		break;
	case ITEM_QUIT_GAME:
		perform_quit_game(app);
		break;
	default:
		break;
	}
}

static void handle_key_event(QamApp *app, const struct input_event *ev) {
	if (ev->type != EV_KEY) return;

	/* Brightness button toggles drop-down menu on key-down */
	if (ev->code == KEY_LEFTBRACE && ev->value == 1) {
		/* If screen was off (0%), wake it cleanly first */
		if (hw_get_backlight() == 0) {
			int restore = app->saved_bright > 0 ? app->saved_bright : 60;
			app->brightness = restore;
			hw_set_backlight(restore);
			if (app->menu_open) close_menu(app);
			else render_frame(app, 0);
			return;
		}
		if (app->menu_open) close_menu(app);
		else open_menu(app);
		return;
	}

	/* Power button medium hold (1..4s) triggers Snapshot & Power Off! */
	if (ev->code == KEY_POWER && ev->value == 1) {
		perform_snapshot_poweroff(app);
		return;
	}

	if (!app->menu_open) return;
	if (ev->value != 1 && ev->value != 2) return; /* press or repeat */

	switch (ev->code) {
	case KEY_UP:
		app->selected = (app->selected - 1 + app->menu_item_count) % app->menu_item_count;
		render_frame(app, 0);
		break;
	case KEY_DOWN:
		app->selected = (app->selected + 1) % app->menu_item_count;
		render_frame(app, 0);
		break;
	case KEY_LEFT:
		adjust_selected(app, -1);
		break;
	case KEY_RIGHT:
		adjust_selected(app, +1);
		break;
	case KEY_LEFTCTRL: /* A */
	case KEY_ENTER:    /* START */
		if (ev->value == 1) activate_selected(app);
		break;
	case KEY_LEFTALT:  /* B */
	case KEY_ESC:      /* SELECT */
		if (ev->value == 1) close_menu(app);
		break;
	default:
		break;
	}
}

/* =========================================================================
 * Toast UNIX Datagram Socket (/tmp/rs97_toast.sock)
 * ========================================================================= */

static int open_toast_socket(void) {
	unlink(TOAST_SOCK_PATH);
	int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
	if (fd < 0) return -1;
	struct sockaddr_un sun;
	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	snprintf(sun.sun_path, sizeof(sun.sun_path), "%s", TOAST_SOCK_PATH);
	if (bind(fd, (struct sockaddr *)&sun, sizeof(sun)) < 0) {
		close(fd);
		return -1;
	}
	chmod(TOAST_SOCK_PATH, 0666);
	fcntl(fd, F_SETFL, O_NONBLOCK);
	return fd;
}

static int find_gpio_keys_evdev(void) {
	for (int i = 0; i < 8; i++) {
		char path[32];
		snprintf(path, sizeof(path), "/dev/input/event%d", i);
		int fd = open(path, O_RDONLY | O_NONBLOCK);
		if (fd < 0) continue;
		char name[64] = "";
		if (ioctl(fd, EVIOCGNAME(sizeof(name)), name) >= 0) {
			if (strstr(name, "GPIO") || strstr(name, "gpio") || strstr(name, "keys"))
				return fd;
		}
		close(fd);
	}
	return open("/dev/input/event0", O_RDONLY | O_NONBLOCK);
}

#ifdef RS97_HOST_TEST
static void save_ppm_aspect(const char *path, const uint16_t *fb) {
	/* Expand 320x480 -> 640x480 (exact 4:3 physical appearance of Y030XX067A!) */
	FILE *f = fopen(path, "wb");
	if (!f) return;
	fprintf(f, "P6\n640 480\n255\n");
	for (int y = 0; y < OSD_H; y++) {
		for (int x = 0; x < OSD_W; x++) {
			uint16_t c = fb[y * OSD_W + x];
			uint8_t rgb[3];
			if (c == 0) {
				/* Checkerboard backdrop representing live game behind transparent FG0 */
				int chk = (((x / 8) + (y / 16)) & 1) ? 44 : 32;
				rgb[0] = (uint8_t)chk;
				rgb[1] = (uint8_t)(chk + 8);
				rgb[2] = (uint8_t)(chk + 18);
			} else {
				rgb[0] = (uint8_t)(((c >> 11) & 0x1F) * 255 / 31);
				rgb[1] = (uint8_t)(((c >> 5)  & 0x3F) * 255 / 63);
				rgb[2] = (uint8_t)((c & 0x1F) * 255 / 31);
			}
			fwrite(rgb, 1, 3, f);
			fwrite(rgb, 1, 3, f);
		}
	}
	fclose(f);
}

int main(void) {
	QamApp app;
	memset(&app, 0, sizeof(app));
	app.osd_fd = -1;
	app.ev_fd = -1;
	app.brightness = 70;
	app.night_warmth = 40;
	app.hud_mode = HUD_FULL;
	app.hud_pos = HUD_TL;
	app.cpu_mhz = 660;
	app.cur_mhz = 660;
	app.ipu_ratio = 3;
	app.ipu_filter = IPU_FLT_CRISP;
	app.ovl_mode = OVL_GBC_LCD;
	app.cur_fps = 60;
	app.cur_cpu_pct = 44;
	app.cur_aux_active = true;
	app.cur_aux_pct = 85;
	app.cur_gpu_active = true;
	app.cur_gpu_pct = 18;
	app.ram_used_mb = 40;
	app.ram_total_mb = 122;
	app.ram_pct = 33;
	app.batt_pct = 82;
	app.session.active = true;
	app.session.pid = 9999;
	snprintf(app.session.title, sizeof(app.session.title), "Chrono Trigger (SNES)");

	/* 1. Render Drop-Down QAM preview */
	app.menu_open = true;
	app.selected = 2;
	show_toast(&app, "State Saved (Slot 9)", 5000);
	render_frame(&app, 0);
	save_ppm_aspect("preview_qam_dropdown.ppm", app.shadow);

	/* 2. Render Live Perf HUD + Toast preview */
	app.menu_open = false;
	render_frame(&app, 0);
	save_ppm_aspect("preview_hud_toast.ppm", app.shadow);

	/* 3. Render Snapshot Modal preview */
	app.modal_active = true;
	snprintf(app.modal_line1, sizeof(app.modal_line1), "Saving game snapshot...");
	snprintf(app.modal_line2, sizeof(app.modal_line2), "Chrono Trigger (SNES)");
	render_frame(&app, 0);
	save_ppm_aspect("preview_snapshot_modal.ppm", app.shadow);

	printf("HOST_TEST_OK: generated preview_qam_dropdown.ppm, preview_hud_toast.ppm, preview_snapshot_modal.ppm\n");
	return 0;
}
#else
int main(void) {
	signal(SIGTERM, handle_term);
	signal(SIGINT, handle_term);
	signal(SIGPIPE, SIG_IGN);

	QamApp app;
	memset(&app, 0, sizeof(app));
	app.osd_fd = -1;
	app.ev_fd = -1;
	app.toast_fd = -1;
	app.thumb_loaded_slot = -1;
	app.saved_bright = 70;
	app.saved_warmth = 50;

	/* Open hardware Dual-OSD FG0 (/dev/jz_osd0) */
	app.osd_fd = open("/dev/jz_osd0", O_RDWR);
	if (app.osd_fd < 0) {
		fprintf(stderr, "rs97-qamd: /dev/jz_osd0 unavailable (%s); exiting safely\n", strerror(errno));
		return 1;
	}

	struct jz_osd0_info info;
	if (ioctl(app.osd_fd, JZ_OSD0_IOC_GET_INFO, &info) < 0) {
		fprintf(stderr, "rs97-qamd: JZ_OSD0_IOC_GET_INFO failed\n");
		close(app.osd_fd);
		return 1;
	}
	app.osd_size = info.size;
	app.ipu_ratio = (int)info.ipu_ratio;
	app.osd_mmap = mmap(NULL, app.osd_size, PROT_READ | PROT_WRITE, MAP_SHARED, app.osd_fd, 0);
	if (app.osd_mmap == MAP_FAILED) {
		fprintf(stderr, "rs97-qamd: mmap /dev/jz_osd0 failed\n");
		close(app.osd_fd);
		return 1;
	}

	app.ev_fd = find_gpio_keys_evdev();
	if (app.ev_fd < 0) {
		fprintf(stderr, "rs97-qamd: unable to open gpio-keys evdev\n");
		munmap(app.osd_mmap, app.osd_size);
		close(app.osd_fd);
		return 1;
	}

	app.toast_fd = open_toast_socket();

	/* Hand over Brightness + Power-hold keys to userspace (kernel auto-restores on close!) */
	write_proc_str("/proc/jz/backlight_key", "1\n");
	write_proc_str("/proc/jz/power_key", "1\n");

	qam_load_conf(&app);
	/* Apply persisted hardware IPU filter on startup */
	if (app.ipu_filter != IPU_FLT_SMOOTH) {
		uint32_t nf = (uint32_t)app.ipu_filter;
		ioctl(app.osd_fd, JZ_OSD0_IOC_SET_IPU_FILTER, &nf);
	}
	app.brightness = hw_get_backlight();
	app.cpu_mhz = hw_get_clock_mhz();
	app.batt_pct = hw_sample_battery(&app);
	app.last_batt_ms = now_ms();
	sample_telemetry(&app);
	render_frame(&app, 0);

	uint64_t last_hud_ms = now_ms();

	while (g_running) {
		struct pollfd pfds[2];
		int nfds = 0;
		pfds[nfds].fd = app.ev_fd;
		pfds[nfds].events = POLLIN;
		nfds++;
		if (app.toast_fd >= 0) {
			pfds[nfds].fd = app.toast_fd;
			pfds[nfds].events = POLLIN;
			nfds++;
		}

		/* Sleep efficiently: 1000ms when HUD/toast active, 5000ms when completely idle (0% CPU!) */
		bool has_toast = (app.toast_msg[0] && now_ms() < app.toast_until_ms);
		int timeout_ms = (app.menu_open || app.hud_mode != HUD_OFF || has_toast) ? 500 : 5000;
		int r = poll(pfds, (nfds_t)nfds, timeout_ms);

		if (r > 0) {
			if (pfds[0].revents & POLLIN) {
				struct input_event evs[16];
				ssize_t n = read(app.ev_fd, evs, sizeof(evs));
				if (n > 0) {
					int count = (int)(n / (ssize_t)sizeof(struct input_event));
					for (int i = 0; i < count && g_running; i++) {
						handle_key_event(&app, &evs[i]);
					}
				}
			}
			if (nfds > 1 && (pfds[1].revents & POLLIN)) {
				char tbuf[64];
				ssize_t tn = recv(app.toast_fd, tbuf, sizeof(tbuf) - 1, 0);
				if (tn > 0) {
					tbuf[tn] = '\0';
					trim_crlf(tbuf);
					if (tbuf[0]) {
						show_toast(&app, tbuf, 2200);
						render_frame(&app, 0);
					}
				}
			}
		}

		uint64_t t = now_ms();
		/* Periodic battery check (every 15s) */
		if (t - app.last_batt_ms >= 15000) {
			app.last_batt_ms = t;
			app.batt_pct = hw_sample_battery(&app);
			if (app.batt_pct >= 0 && app.batt_pct <= 5 && !app.warned_5) {
				app.warned_5 = true;
				show_toast(&app, "CRITICAL BATTERY (5%)", 4000);
				render_frame(&app, 0);
			} else if (app.batt_pct >= 0 && app.batt_pct <= 15 && !app.warned_15) {
				app.warned_15 = true;
				show_toast(&app, "Low Battery (15%)", 3000);
				render_frame(&app, 0);
			} else if (app.batt_pct > 20 || app.batt_pct < 0) {
				app.warned_15 = false;
				app.warned_5 = false;
			}
		}

		/* Expire toast or refresh 1 Hz Perf HUD */
		if (app.toast_msg[0] && t >= app.toast_until_ms) {
			app.toast_msg[0] = '\0';
			render_frame(&app, 0);
		}
		if ((app.hud_mode != HUD_OFF || app.menu_open) && t - last_hud_ms >= 1000) {
			last_hud_ms = t;
			sample_telemetry(&app);
			render_frame(&app, 0);
		}
	}

	/* Clean shutdown (kernel .release() also auto-restores stock keys!) */
	if (app.grabbed && app.ev_fd >= 0) ioctl(app.ev_fd, EVIOCGRAB, 0);
	write_proc_str("/proc/jz/backlight_key", "0\n");
	write_proc_str("/proc/jz/power_key", "0\n");
	if (app.toast_fd >= 0) { close(app.toast_fd); unlink(TOAST_SOCK_PATH); }
	if (app.ev_fd >= 0) close(app.ev_fd);
	if (app.osd_mmap && app.osd_mmap != MAP_FAILED) munmap(app.osd_mmap, app.osd_size);
	if (app.osd_fd >= 0) close(app.osd_fd);
	return 0;
}
#endif
