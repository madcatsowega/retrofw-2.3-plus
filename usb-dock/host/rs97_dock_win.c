/*
 * rs97_dock_win.c v2.0 — Zero-Dependency Windows 10/11 (x64 & ARM64) RS-97 Plus USB Dock
 *
 * Full feature parity with the Linux PyQt5 USB Dock in a single standalone ~80 KB .exe:
 *   - Dark-themed Windows 10/11 launcher + live handheld telemetry (CPU/Bat/RAM/IPU/AUX)
 *   - System tray icon that polls 169.254.1.1 & auto-pops up on USB connect
 *   - Self-installing Start-with-Windows (%LOCALAPPDATA%\RS97Dock\rs97-dock.exe)
 *   - Live Big-Screen Video (:9700, PAL8_RLE + RLE16 + RAW) & Win32 waveOut Audio (:9702)
 *     with full Controls Toolbar (Aspect, Sharp/Smooth, CRT Scanlines, Fast/Native, 60/30 FPS,
 *     HUD, PC Audio, Mute Handheld Speaker, Blank LCD, BMP Screenshot, Fullscreen)
 *   - Native Dual-Pane File Commander (Computer <-> RS-97 Plus, recursive upload/download)
 *   - Built-in VT100 Root Terminal (--telnet) & Pocket AI Terminal (--ai) — zero external tools!
 *   - One-click Save Backup (%USERPROFILE%\RS97-Backups\*.tar.gz)
 *
 * Cross-compile on Linux via Zig:
 *   zig cc -target x86_64-windows-gnu -O2 -s -DUNICODE -D_UNICODE -Wl,--subsystem,windows \
 *       rs97_dock_win.c -o rs97-dock.exe -lws2_32 -lgdi32 -luser32 -lshell32 -lwinmm -lcomctl32 -ldwmapi
 */

#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <mmsystem.h>
#include <shellapi.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RS97_IP          "169.254.1.1"
#define STREAM_PORT      9700
#define AUDIO_PORT       9702
#define FRAME_MAGIC      0x37395352U
#define AUDIO_MAGIC      0x41373952U
#define AUDIO_FLAG_MUTED (1U << 0)

#define ENC_FULL_RAW        0
#define ENC_DIRTY_RAW       1
#define ENC_DIRTY_RLE16     2
#define ENC_DIRTY_PAL8_RLE  3
#define FMT_RGB565          1
#define FMT_XRGB8888        2
#define FLAG_IPU_SRC        (1U << 0)
#define FLAG_BL_OFF         (1U << 1)
#define FLAG_DOWNSCALED     (1U << 2)
#define FLAG_AUX_ENC        (1U << 3)

#define WM_TRAYICON       (WM_APP + 1)
#define WM_POLL_RESULT    (WM_APP + 3)
#define WM_BACKUP_DONE    (WM_APP + 4)
#define WM_AUDIO_STATUS   (WM_APP + 5)
#define WM_STUDIO_DONE    (WM_APP + 6)

#define ID_TIMER_POLL     100

/* Tray & Launcher command IDs */
#define IDM_OPEN_POPUP    1001
#define IDM_VIDEO_OUT     1002
#define IDM_COMMANDER     1003
#define IDM_OPEN_TERM     1004
#define IDM_OPEN_AI       1005
#define IDM_OPEN_WEB      1006
#define IDM_BACKUP        1007
#define IDM_OPEN_STUDIO   1008
#define IDM_QUIT          1009

#define IDC_STATUS        2001
#define IDC_TELEM         2002
#define IDC_BTN_VIDEO     2003
#define IDC_BTN_CMD       2004
#define IDC_BTN_WEB       2005
#define IDC_BTN_TERM      2006
#define IDC_BTN_AI        2007
#define IDC_BTN_BACKUP    2008
#define IDC_BTN_BL        2009
#define IDC_BTN_MUTE      2010
#define IDC_BTN_HIDE      2011
#define IDC_CHK_AUTO      2012
#define IDC_CHK_STARTUP   2013
#define IDC_BTN_STUDIO    2014

/* Viewer toolbar button IDs */
#define IDC_V_ASPECT      4001
#define IDC_V_FILTER      4002
#define IDC_V_CRT         4003
#define IDC_V_MODE        4004
#define IDC_V_FPS         4005
#define IDC_V_HUD         4006
#define IDC_V_AUDIO       4007
#define IDC_V_MUTEHH      4008
#define IDC_V_BL          4009
#define IDC_V_SHOT        4010
#define IDC_V_FULL        4011

#define VBAR_HEIGHT       38

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint16_t width;
    uint16_t height;
    uint8_t  fmt;
    uint8_t  encoding;
    uint16_t flags;
    uint32_t payload_len;
} rs97_frame_hdr_t;

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t rate;
    uint8_t  channels;
    uint8_t  flags;
    uint16_t reserved;
    uint32_t payload_len;
} rs97_audio_hdr_t;

/* Shared globals (also referenced by rs97_win_commander.h) */
HINSTANCE g_hInst;
HFONT g_fontUI    = NULL;
HFONT g_fontBold  = NULL;
HFONT g_fontTitle = NULL;
HFONT g_fontMono  = NULL;
HBRUSH g_brBg     = NULL;
HBRUSH g_brCard   = NULL;
HBRUSH g_brBar    = NULL;

static HWND g_hwndLauncher = NULL;
static HWND g_hwndViewer   = NULL;
static HWND g_lblStatus    = NULL;
static HWND g_lblTelem     = NULL;
static HWND g_chkAuto      = NULL;
static HWND g_chkStartup   = NULL;
static HWND g_btnBl        = NULL;
static HWND g_btnMute      = NULL;
static NOTIFYICONDATAW g_nid;
static BOOL g_online       = FALSE;
static BOOL g_autoPopup    = TRUE;
static BOOL g_pollRunning  = FALSE;

typedef struct {
    BOOL online;
    int clock_mhz, bat_pct, mem_free, mem_total, w, h;
    BOOL charging, ipu, bl_off, spk_muted;
    BOOL has_studio;
    char studio_ver[64];
} telem_t;
static telem_t g_telem;

/* Viewer state */
static CRITICAL_SECTION g_fbLock;
static uint32_t *g_rgb32   = NULL;
static int g_fbW = 0, g_fbH = 0;
static uint16_t g_fbFlags  = 0;
static uint8_t  g_fbEnc    = 0;
static double   g_fpsVal   = 0.0;
static double   g_kbpsVal  = 0.0;
static volatile LONG g_streamStop = 0;
static volatile LONG g_pendingCmd = 0;
static volatile LONG g_audioCmd   = 0;
static volatile LONG g_pcAudioOn  = 1;
static HANDLE g_streamThread = NULL;
static HANDLE g_audioThread  = NULL;
static int  g_aspectMode   = 0; /* 0 = 4:3, 1 = Integer, 2 = Fill */
static BOOL g_smoothScale  = FALSE;
static BOOL g_scanlines    = FALSE;
static BOOL g_fastMode     = TRUE;
static int  g_fpsCap       = 60;
static BOOL g_showHud      = TRUE;
static BOOL g_hhMuted      = FALSE;
static uint32_t g_audRate  = 0;
static uint8_t  g_audCh    = 2;
static BOOL g_fullscreen   = FALSE;
static WINDOWPLACEMENT g_wpPrev;
static wchar_t g_toast[128] = L"";
static DWORD   g_toastUntil = 0;

void apply_dark_titlebar(HWND hwnd) {
    BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
}

#include "rs97_win_http.h"

/* Forward declaration for commander backup button */
void start_backup_saves(HWND notify_hwnd);

#include "rs97_win_commander.h"

static int recv_exact(SOCKET s, void *buf, int n) {
    uint8_t *p = (uint8_t *)buf;
    int got = 0;
    while (got < n) {
        int r = recv(s, (char *)(p + got), n - got, 0);
        if (r <= 0) return -1;
        got += r;
    }
    return 0;
}

/* ==================== Backup Saves Worker ==================== */
typedef struct {
    HWND notify;
    wchar_t saved_path[MAX_PATH];
    BOOL ok;
} backup_ctx_t;

static backup_ctx_t g_bkCtx;
static volatile LONG g_bkRunning = 0;

static DWORD WINAPI backup_thread_proc(LPVOID arg) {
    (void)arg;
    wchar_t home[MAX_PATH] = L"C:\\", dir[MAX_PATH];
    GetEnvironmentVariableW(L"USERPROFILE", home, MAX_PATH);
    swprintf(dir, MAX_PATH, L"%ls\\RS97-Backups", home);
    CreateDirectoryW(dir, NULL);

    SYSTEMTIME st;
    GetLocalTime(&st);
    swprintf(g_bkCtx.saved_path, MAX_PATH,
             L"%ls\\rs97_saves_%04d%02d%02d_%02d%02d%02d.tar.gz",
             dir, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);

    g_bkCtx.ok = (win_http_download_file("/api/backup", g_bkCtx.saved_path, NULL, NULL, NULL) == 0);
    InterlockedExchange(&g_bkRunning, 0);
    if (g_hwndLauncher) PostMessageW(g_hwndLauncher, WM_BACKUP_DONE, (WPARAM)g_bkCtx.ok, 0);
    return 0;
}

void start_backup_saves(HWND notify_hwnd) {
    if (InterlockedCompareExchange(&g_bkRunning, 1, 0) != 0) return;
    g_bkCtx.notify = notify_hwnd;
    if (g_cmd.hwnd && notify_hwnd == g_cmd.hwnd) cmd_set_status(L"Backing up all saves to %USERPROFILE%\\RS97-Backups...");
    else if (g_lblTelem) SetWindowTextW(g_lblTelem, L"Backing up all game & E-Reader saves...");
    HANDLE th = CreateThread(NULL, 0, backup_thread_proc, NULL, 0, NULL);
    if (th) CloseHandle(th);
}

/* ==================== Poll & Live Telemetry Thread ==================== */
static DWORD WINAPI poll_thread_proc(LPVOID arg) {
    (void)arg;
    telem_t t;
    memset(&t, 0, sizeof(t));
    char *body = NULL;
    size_t blen = 0;
    int code = win_http_request("GET", "/api/status", &body, &blen, 700);
    if (code == 200 && body) {
        t.online    = TRUE;
        t.clock_mhz = json_get_int(body, "clock_mhz", 0);
        t.bat_pct   = json_get_int(body, "battery_pct", 0);
        t.charging  = json_get_bool(body, "charging", FALSE);
        t.mem_free  = json_get_int(body, "mem_free_mb", 0);
        t.mem_total = json_get_int(body, "mem_total_mb", 0);
        t.w         = json_get_int(body, "width", 0);
        t.h         = json_get_int(body, "height", 0);
        t.ipu       = json_get_bool(body, "ipu", FALSE);
        t.bl_off     = json_get_bool(body, "backlight_off", FALSE);
        t.spk_muted  = json_get_bool(body, "speaker_muted", FALSE);
        t.has_studio = json_get_bool(body, "has_ereader_studio", FALSE);
        json_get_str(body, "ereader_studio_ver", t.studio_ver, sizeof(t.studio_ver));
        free(body);
    } else {
        free(body);
        if (!g_hwndViewer) {
            int s = win_connect_timeout(RS97_IP, STREAM_PORT, 350);
            if (s >= 0) { closesocket((SOCKET)s); t.online = TRUE; }
        } else {
            t.online = TRUE;
        }
    }
    g_telem = t;
    if (g_hwndLauncher) PostMessageW(g_hwndLauncher, WM_POLL_RESULT, (WPARAM)t.online, 0);
    return 0;
}

/* ==================== Video Decoder & Stream Thread ==================== */
static void convert_row_rgb565_to_bgra(uint32_t *dst, const uint8_t *src, int w) {
    const uint16_t *p = (const uint16_t *)src;
    for (int x = 0; x < w; x++) {
        uint16_t c = p[x];
        uint32_t r = ((c >> 11) & 0x1FU) * 255U / 31U;
        uint32_t g = ((c >> 5)  & 0x3FU) * 255U / 63U;
        uint32_t b = (c & 0x1FU) * 255U / 31U;
        dst[x] = (r << 16) | (g << 8) | b;
    }
}

static void decode_rle16_row_to_bgra(uint32_t *dst, const uint8_t *src, size_t len, int w) {
    size_t p = 0;
    int x = 0;
    while (p < len && x < w) {
        uint8_t tok = src[p++];
        if (tok & 0x80) {
            int run = (tok & 0x7F) + 2;
            if (p + 2 > len) break;
            uint16_t c = (uint16_t)(src[p] | (src[p + 1] << 8));
            p += 2;
            uint32_t r = ((c >> 11) & 0x1FU) * 255U / 31U;
            uint32_t g = ((c >> 5)  & 0x3FU) * 255U / 63U;
            uint32_t b = (c & 0x1FU) * 255U / 31U;
            uint32_t bgra = (r << 16) | (g << 8) | b;
            while (run-- > 0 && x < w) dst[x++] = bgra;
        } else {
            int lit = (tok & 0x7F) + 1;
            while (lit-- > 0 && x < w && p + 2 <= len) {
                uint16_t c = (uint16_t)(src[p] | (src[p + 1] << 8));
                p += 2;
                uint32_t r = ((c >> 11) & 0x1FU) * 255U / 31U;
                uint32_t g = ((c >> 5)  & 0x3FU) * 255U / 63U;
                uint32_t b = (c & 0x1FU) * 255U / 31U;
                dst[x++] = (r << 16) | (g << 8) | b;
            }
        }
    }
}

static int recv_exact_stream(SOCKET s, void *buf, int n, int max_idle_ms) {
    uint8_t *p = (uint8_t *)buf;
    int got = 0;
    int idle_ms = 0;
    while (got < n && !InterlockedCompareExchange(&g_streamStop, 0, 0)) {
        LONG cmd = InterlockedExchange(&g_pendingCmd, 0);
        if (cmd != 0) {
            char c = (char)cmd;
            if (send(s, &c, 1, 0) <= 0) return -1;
            if (c == 'Q') return -2;
        }
        int r = recv(s, (char *)(p + got), n - got, 0);
        if (r > 0) {
            got += r;
            idle_ms = 0;
            continue;
        }
        if (r < 0 && WSAGetLastError() == WSAETIMEDOUT) {
            idle_ms += 400;
            if (got == 0 && idle_ms < max_idle_ms) continue;
            if (got > 0 && idle_ms < 2500) continue;
            return -1;
        }
        return -1;
    }
    return (got == n) ? 0 : -1;
}

static DWORD WINAPI stream_thread_proc(LPVOID arg) {
    (void)arg;
    uint8_t *payload = NULL;
    size_t payload_cap = 0;

    while (!InterlockedCompareExchange(&g_streamStop, 0, 0)) {
        int si = win_connect_timeout(RS97_IP, STREAM_PORT, 2500);
        if (si < 0) {
            Sleep(450);
            continue;
        }
        SOCKET s = (SOCKET)si;
        int rcvbuf = 131072;
        setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&rcvbuf, sizeof(rcvbuf));
        DWORD rcvto = 400;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&rcvto, sizeof(rcvto));
        BOOL ka = TRUE;
        setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, (const char *)&ka, sizeof(ka));

        /* Re-apply non-default FPS/mode settings after a reconnect */
        if (g_fpsCap == 30) { char c = '3'; send(s, &c, 1, 0); }
        if (!g_fastMode)    { char c = 'D'; send(s, &c, 1, 0); }

        DWORD t0 = GetTickCount();
        int fps_frames = 0;
        uint64_t fps_bytes = 0;

        while (!InterlockedCompareExchange(&g_streamStop, 0, 0)) {
            LONG cmd = InterlockedExchange(&g_pendingCmd, 0);
            if (cmd != 0) {
                char c = (char)cmd;
                if (send(s, &c, 1, 0) <= 0) break;
                if (c == 'Q') { InterlockedExchange(&g_streamStop, 1); break; }
            }

            rs97_frame_hdr_t hdr;
            int hrc = recv_exact_stream(s, &hdr, (int)sizeof(hdr), 8000);
            if (hrc < 0) break;
            if (hdr.magic != FRAME_MAGIC || hdr.width == 0 || hdr.height == 0 ||
                hdr.width > 1024 || hdr.height > 768) break;

            if (hdr.payload_len > payload_cap) {
                uint8_t *np = (uint8_t *)realloc(payload, hdr.payload_len + 64);
                if (!np) break;
                payload = np;
                payload_cap = hdr.payload_len + 64;
            }
            if (hdr.payload_len > 0) {
                if (recv_exact_stream(s, payload, (int)hdr.payload_len, 4000) < 0) break;
            }

            int bpp = (hdr.fmt == FMT_XRGB8888) ? 4 : 2;
            int row_bytes = hdr.width * bpp;

            EnterCriticalSection(&g_fbLock);
            if (g_fbW != hdr.width || g_fbH != hdr.height || !g_rgb32) {
                uint32_t *nb = (uint32_t *)realloc(g_rgb32, (size_t)hdr.width * hdr.height * 4);
                if (nb) {
                    g_rgb32 = nb;
                    g_fbW = hdr.width;
                    g_fbH = hdr.height;
                    memset(g_rgb32, 0, (size_t)g_fbW * g_fbH * 4);
                }
            }
            g_fbFlags = hdr.flags;
            g_fbEnc   = hdr.encoding;
            if (g_rgb32 && hdr.payload_len > 0) {
                if (hdr.encoding == ENC_FULL_RAW && (int)hdr.payload_len == row_bytes * hdr.height) {
                    for (int y = 0; y < hdr.height; y++) {
                        uint32_t *dst = g_rgb32 + (size_t)y * hdr.width;
                        const uint8_t *src = payload + (size_t)y * row_bytes;
                        if (bpp == 2) convert_row_rgb565_to_bgra(dst, src, hdr.width);
                        else memcpy(dst, src, (size_t)row_bytes);
                    }
                } else if (hdr.encoding == ENC_DIRTY_RAW) {
                    size_t pos = 0, step = 2 + (size_t)row_bytes;
                    while (pos + step <= hdr.payload_len) {
                        int y = payload[pos] | (payload[pos + 1] << 8);
                        pos += 2;
                        if (y < hdr.height) {
                            uint32_t *dst = g_rgb32 + (size_t)y * hdr.width;
                            const uint8_t *src = payload + pos;
                            if (bpp == 2) convert_row_rgb565_to_bgra(dst, src, hdr.width);
                            else memcpy(dst, src, (size_t)row_bytes);
                        }
                        pos += (size_t)row_bytes;
                    }
                } else if (hdr.encoding == ENC_DIRTY_RLE16) {
                    size_t pos = 0;
                    while (pos + 4 <= hdr.payload_len) {
                        int y = payload[pos] | (payload[pos + 1] << 8);
                        uint16_t lf = (uint16_t)(payload[pos + 2] | (payload[pos + 3] << 8));
                        pos += 4;
                        int is_raw = (lf & 0x8000U) != 0;
                        size_t dlen = lf & 0x7FFFU;
                        if (pos + dlen > hdr.payload_len) break;
                        if (y < hdr.height) {
                            uint32_t *dst = g_rgb32 + (size_t)y * hdr.width;
                            if (is_raw && (int)dlen == row_bytes)
                                convert_row_rgb565_to_bgra(dst, payload + pos, hdr.width);
                            else
                                decode_rle16_row_to_bgra(dst, payload + pos, dlen, hdr.width);
                        }
                        pos += dlen;
                    }
                } else if (hdr.encoding == ENC_DIRTY_PAL8_RLE && hdr.payload_len >= 2) {
                    uint16_t ncolors = (uint16_t)(payload[0] | (payload[1] << 8));
                    size_t pos = 2 + (size_t)ncolors * 2;
                    if (ncolors > 0 && ncolors <= 256 && pos <= hdr.payload_len) {
                        uint32_t pal32[256];
                        for (uint16_t i = 0; i < ncolors; i++) {
                            uint16_t c = (uint16_t)(payload[2 + i * 2] | (payload[3 + i * 2] << 8));
                            uint32_t r = ((c >> 11) & 0x1FU) * 255U / 31U;
                            uint32_t g = ((c >> 5)  & 0x3FU) * 255U / 63U;
                            uint32_t b = (c & 0x1FU) * 255U / 31U;
                            pal32[i] = (r << 16) | (g << 8) | b;
                        }
                        while (pos + 4 <= hdr.payload_len) {
                            int y = payload[pos] | (payload[pos + 1] << 8);
                            uint16_t lf = (uint16_t)(payload[pos + 2] | (payload[pos + 3] << 8));
                            pos += 4;
                            int is_raw = (lf & 0x8000U) != 0;
                            size_t dlen = lf & 0x7FFFU;
                            if (pos + dlen > hdr.payload_len) break;
                            if (y < hdr.height) {
                                uint32_t *dst = g_rgb32 + (size_t)y * hdr.width;
                                if (is_raw && (int)dlen == hdr.width) {
                                    for (int x = 0; x < hdr.width; x++) dst[x] = pal32[payload[pos + x]];
                                } else {
                                    size_t sp = pos, se = pos + dlen;
                                    int x = 0;
                                    while (sp < se && x < hdr.width) {
                                        uint8_t tok = payload[sp++];
                                        if (tok & 0x80) {
                                            int run = (tok & 0x7F) + 2;
                                            if (sp >= se) break;
                                            uint32_t col = pal32[payload[sp++]];
                                            while (run-- > 0 && x < hdr.width) dst[x++] = col;
                                        } else {
                                            int lit = (tok & 0x7F) + 1;
                                            while (lit-- > 0 && x < hdr.width && sp < se) dst[x++] = pal32[payload[sp++]];
                                        }
                                    }
                                }
                            }
                            pos += dlen;
                        }
                    }
                }
                fps_frames++;
                fps_bytes += 16 + hdr.payload_len;
            }
            DWORD now = GetTickCount();
            DWORD dt = now - t0;
            if (dt >= 1000) {
                g_fpsVal  = (double)fps_frames * 1000.0 / (double)dt;
                g_kbpsVal = ((double)fps_bytes / 1024.0) * 1000.0 / (double)dt;
                fps_frames = 0;
                fps_bytes = 0;
                t0 = now;
            }
            LeaveCriticalSection(&g_fbLock);

            if ((hdr.payload_len > 0 || dt >= 1000) && g_hwndViewer) {
                RECT rc;
                GetClientRect(g_hwndViewer, &rc);
                if (!g_fullscreen) rc.top = VBAR_HEIGHT;
                InvalidateRect(g_hwndViewer, &rc, FALSE);
            }
        }

        if (InterlockedCompareExchange(&g_streamStop, 0, 0)) {
            char q = 'Q';
            send(s, &q, 1, 0);
        }
        closesocket(s);
        if (!InterlockedCompareExchange(&g_streamStop, 0, 0)) {
            Sleep(350);
        }
    }

    free(payload);
    return 0;
}

/* ==================== Win32 waveOut Audio Thread (:9702) ==================== */
#define WAV_SLOTS    8
#define WAV_SLOT_CAP 16384

static void wave_close_all(HWAVEOUT *phwo, WAVEHDR *hdrs) {
    if (*phwo) {
        waveOutReset(*phwo);
        for (int i = 0; i < WAV_SLOTS; i++) {
            if (hdrs[i].dwFlags & WHDR_PREPARED)
                waveOutUnprepareHeader(*phwo, &hdrs[i], sizeof(WAVEHDR));
            hdrs[i].dwFlags = 0;
        }
        waveOutClose(*phwo);
        *phwo = NULL;
    }
}

static DWORD WINAPI audio_thread_proc(LPVOID arg) {
    (void)arg;
    HWAVEOUT hwo = NULL;
    WAVEHDR hdrs[WAV_SLOTS];
    uint8_t *bufs[WAV_SLOTS];
    memset(hdrs, 0, sizeof(hdrs));
    for (int i = 0; i < WAV_SLOTS; i++) bufs[i] = (uint8_t *)malloc(WAV_SLOT_CAP);
    uint8_t *rx = (uint8_t *)malloc(65536);
    if (!rx) {
        for (int i = 0; i < WAV_SLOTS; i++) free(bufs[i]);
        return 0;
    }

    uint32_t cur_rate = 0;
    uint8_t  cur_ch = 0;
    int slot = 0;

    while (!InterlockedCompareExchange(&g_streamStop, 0, 0)) {
        int si = win_connect_timeout(RS97_IP, AUDIO_PORT, 2000);
        if (si < 0) { Sleep(500); continue; }
        SOCKET s = (SOCKET)si;
        DWORD rcvto = 350;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&rcvto, sizeof(rcvto));

        while (!InterlockedCompareExchange(&g_streamStop, 0, 0)) {
            LONG ac = InterlockedExchange(&g_audioCmd, 0);
            if (ac != 0) { char c = (char)ac; send(s, &c, 1, 0); }

            rs97_audio_hdr_t ah;
            uint8_t *hp = (uint8_t *)&ah;
            int got = 0;
            BOOL ok = TRUE;
            while (got < (int)sizeof(ah) && !InterlockedCompareExchange(&g_streamStop, 0, 0)) {
                int r = recv(s, (char *)(hp + got), (int)sizeof(ah) - got, 0);
                if (r > 0) { got += r; continue; }
                if (r < 0 && WSAGetLastError() == WSAETIMEDOUT) {
                    LONG ac2 = InterlockedExchange(&g_audioCmd, 0);
                    if (ac2 != 0) { char c = (char)ac2; send(s, &c, 1, 0); }
                    continue;
                }
                ok = FALSE;
                break;
            }
            if (!ok || got < (int)sizeof(ah)) break;
            if (ah.magic != AUDIO_MAGIC || ah.payload_len > 65536U) break;

            BOOL muted = (ah.flags & AUDIO_FLAG_MUTED) != 0;
            if (muted != g_hhMuted || (ah.rate > 0 && (ah.rate != g_audRate || ah.channels != g_audCh))) {
                g_hhMuted = muted;
                if (ah.rate > 0) { g_audRate = ah.rate; g_audCh = ah.channels; }
                if (g_hwndViewer) PostMessageW(g_hwndViewer, WM_AUDIO_STATUS, 0, 0);
            }

            if (ah.payload_len > 0) {
                if (recv_exact(s, rx, (int)ah.payload_len) < 0) break;
                if (InterlockedCompareExchange(&g_pcAudioOn, 0, 0) &&
                    ah.rate >= 8000 && ah.rate <= 96000 && (ah.channels == 1 || ah.channels == 2)) {
                    if (!hwo || ah.rate != cur_rate || ah.channels != cur_ch) {
                        wave_close_all(&hwo, hdrs);
                        WAVEFORMATEX wf;
                        memset(&wf, 0, sizeof(wf));
                        wf.wFormatTag      = WAVE_FORMAT_PCM;
                        wf.nChannels       = ah.channels;
                        wf.nSamplesPerSec  = ah.rate;
                        wf.wBitsPerSample  = 16;
                        wf.nBlockAlign     = (WORD)(wf.nChannels * 2);
                        wf.nAvgBytesPerSec = wf.nSamplesPerSec * wf.nBlockAlign;
                        if (waveOutOpen(&hwo, WAVE_MAPPER, &wf, 0, 0, CALLBACK_NULL) == MMSYSERR_NOERROR) {
                            cur_rate = ah.rate;
                            cur_ch   = ah.channels;
                            slot = 0;
                        } else {
                            hwo = NULL;
                        }
                    }
                    if (hwo) {
                        uint32_t rem = ah.payload_len, off = 0;
                        while (rem > 0) {
                            uint32_t chunk = (rem > WAV_SLOT_CAP) ? WAV_SLOT_CAP : rem;
                            WAVEHDR *wh = &hdrs[slot];
                            int wms = 0;
                            while ((wh->dwFlags & WHDR_INQUEUE) && wms < 80) { Sleep(2); wms += 2; }
                            if (wh->dwFlags & WHDR_INQUEUE) break;
                            if (wh->dwFlags & WHDR_PREPARED) waveOutUnprepareHeader(hwo, wh, sizeof(WAVEHDR));
                            memcpy(bufs[slot], rx + off, chunk);
                            memset(wh, 0, sizeof(WAVEHDR));
                            wh->lpData = (LPSTR)bufs[slot];
                            wh->dwBufferLength = chunk;
                            if (waveOutPrepareHeader(hwo, wh, sizeof(WAVEHDR)) == MMSYSERR_NOERROR)
                                waveOutWrite(hwo, wh, sizeof(WAVEHDR));
                            slot = (slot + 1) % WAV_SLOTS;
                            off += chunk;
                            rem -= chunk;
                        }
                    }
                }
            }
        }
        closesocket(s);
    }

    wave_close_all(&hwo, hdrs);
    for (int i = 0; i < WAV_SLOTS; i++) free(bufs[i]);
    free(rx);
    return 0;
}

/* ==================== Viewer Window (Controls Toolbar + HUD + CRT + Screenshot) ==================== */
static void viewer_toast(const wchar_t *msg) {
    wcsncpy(g_toast, msg, 127);
    g_toast[127] = L'\0';
    g_toastUntil = GetTickCount() + 2200;
    if (g_hwndViewer) InvalidateRect(g_hwndViewer, NULL, FALSE);
}

static void viewer_save_screenshot(void) {
    EnterCriticalSection(&g_fbLock);
    int w = g_fbW, h = g_fbH;
    if (!g_rgb32 || w <= 0 || h <= 0) {
        LeaveCriticalSection(&g_fbLock);
        return;
    }
    size_t rowBytes = ((size_t)w * 3 + 3) & ~3ULL;
    size_t imgSize = rowBytes * (size_t)h;
    uint8_t *bgr = (uint8_t *)calloc(1, imgSize);
    if (bgr) {
        for (int y = 0; y < h; y++) {
            const uint32_t *src = g_rgb32 + (size_t)(h - 1 - y) * w;
            uint8_t *dst = bgr + (size_t)y * rowBytes;
            for (int x = 0; x < w; x++) {
                uint32_t px = src[x];
                dst[x * 3 + 0] = (uint8_t)(px & 0xFF);
                dst[x * 3 + 1] = (uint8_t)((px >> 8) & 0xFF);
                dst[x * 3 + 2] = (uint8_t)((px >> 16) & 0xFF);
            }
        }
    }
    LeaveCriticalSection(&g_fbLock);
    if (!bgr) return;

    wchar_t home[MAX_PATH] = L"C:\\", dir[MAX_PATH], path[MAX_PATH], fname[64];
    GetEnvironmentVariableW(L"USERPROFILE", home, MAX_PATH);
    swprintf(dir, MAX_PATH, L"%ls\\Pictures", home);
    CreateDirectoryW(dir, NULL);
    swprintf(dir, MAX_PATH, L"%ls\\Pictures\\RS97-Captures", home);
    CreateDirectoryW(dir, NULL);

    SYSTEMTIME st;
    GetLocalTime(&st);
    swprintf(fname, 64, L"rs97_%04d%02d%02d_%02d%02d%02d.bmp",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    swprintf(path, MAX_PATH, L"%ls\\%ls", dir, fname);

    BITMAPFILEHEADER bfh;
    BITMAPINFOHEADER bih;
    memset(&bfh, 0, sizeof(bfh));
    memset(&bih, 0, sizeof(bih));
    bfh.bfType = 0x4D42;
    bfh.bfOffBits = sizeof(bfh) + sizeof(bih);
    bfh.bfSize = bfh.bfOffBits + (DWORD)imgSize;
    bih.biSize = sizeof(bih);
    bih.biWidth = w;
    bih.biHeight = h;
    bih.biPlanes = 1;
    bih.biBitCount = 24;
    bih.biCompression = BI_RGB;
    bih.biSizeImage = (DWORD)imgSize;

    HANDLE hf = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf != INVALID_HANDLE_VALUE) {
        DWORD wr = 0;
        WriteFile(hf, &bfh, sizeof(bfh), &wr, NULL);
        WriteFile(hf, &bih, sizeof(bih), &wr, NULL);
        WriteFile(hf, bgr, (DWORD)imgSize, &wr, NULL);
        CloseHandle(hf);
        wchar_t msg[128];
        swprintf(msg, 128, L"Saved screenshot: Pictures\\RS97-Captures\\%ls", fname);
        viewer_toast(msg);
    }
    free(bgr);
}

static void viewer_refresh_toolbar_labels(HWND hwnd) {
    const wchar_t *anames[3] = { L"Aspect: 4:3", L"Aspect: Int", L"Aspect: Fill" };
    SetDlgItemTextW(hwnd, IDC_V_ASPECT, anames[g_aspectMode % 3]);
    SetDlgItemTextW(hwnd, IDC_V_FILTER, g_smoothScale ? L"Scale: Smooth" : L"Scale: Sharp");
    SetDlgItemTextW(hwnd, IDC_V_CRT,    g_scanlines ? L"CRT: ON" : L"CRT: OFF");
    SetDlgItemTextW(hwnd, IDC_V_MODE,   g_fastMode ? L"Mode: Fast" : L"Mode: Native");
    SetDlgItemTextW(hwnd, IDC_V_FPS,    g_fpsCap == 30 ? L"30 FPS" : L"60 FPS");
    SetDlgItemTextW(hwnd, IDC_V_HUD,    g_showHud ? L"HUD: ON" : L"HUD: OFF");
    SetDlgItemTextW(hwnd, IDC_V_AUDIO,  InterlockedCompareExchange(&g_pcAudioOn, 0, 0) ? L"Audio: ON" : L"Audio: OFF");
    SetDlgItemTextW(hwnd, IDC_V_MUTEHH, g_hhMuted ? L"HH Spk: OFF" : L"HH Spk: ON");
    SetDlgItemTextW(hwnd, IDC_V_BL,     (g_fbFlags & FLAG_BL_OFF) ? L"LCD: OFF" : L"LCD: ON");
}

static void viewer_show_toolbar(HWND hwnd, BOOL vis) {
    int sw = vis ? SW_SHOW : SW_HIDE;
    for (int id = IDC_V_ASPECT; id <= IDC_V_FULL; id++) {
        HWND b = GetDlgItem(hwnd, id);
        if (b) ShowWindow(b, sw);
    }
}

static void toggle_viewer_fullscreen(HWND hwnd) {
    DWORD style = GetWindowLongW(hwnd, GWL_STYLE);
    if (!g_fullscreen) {
        MONITORINFO mi;
        memset(&mi, 0, sizeof(mi));
        mi.cbSize = sizeof(mi);
        g_wpPrev.length = sizeof(g_wpPrev);
        if (GetWindowPlacement(hwnd, &g_wpPrev) &&
            GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi)) {
            g_fullscreen = TRUE;
            viewer_show_toolbar(hwnd, FALSE);
            SetWindowLongW(hwnd, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
            SetWindowPos(hwnd, HWND_TOP,
                         mi.rcMonitor.left, mi.rcMonitor.top,
                         mi.rcMonitor.right - mi.rcMonitor.left,
                         mi.rcMonitor.bottom - mi.rcMonitor.top,
                         SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        }
    } else {
        g_fullscreen = FALSE;
        SetWindowLongW(hwnd, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(hwnd, &g_wpPrev);
        SetWindowPos(hwnd, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        viewer_show_toolbar(hwnd, TRUE);
    }
}

static void viewer_handle_action(HWND hwnd, int id) {
    switch (id) {
    case IDC_V_ASPECT:
        g_aspectMode = (g_aspectMode + 1) % 3;
        viewer_toast(g_aspectMode == 0 ? L"Aspect: 4:3 Classic" : (g_aspectMode == 1 ? L"Aspect: Crisp Integer" : L"Aspect: Fill Window"));
        break;
    case IDC_V_FILTER:
        g_smoothScale = !g_smoothScale;
        viewer_toast(g_smoothScale ? L"Scaling: Smooth Bilinear" : L"Scaling: Sharp Nearest");
        break;
    case IDC_V_CRT:
        g_scanlines = !g_scanlines;
        viewer_toast(g_scanlines ? L"CRT Scanlines: ON" : L"CRT Scanlines: OFF");
        break;
    case IDC_V_MODE:
        g_fastMode = !g_fastMode;
        InterlockedExchange(&g_pendingCmd, 'D');
        viewer_toast(g_fastMode ? L"Mode: Fast 2x (480p)" : L"Mode: Native Full-Res");
        break;
    case IDC_V_FPS:
        g_fpsCap = (g_fpsCap == 60) ? 30 : 60;
        InterlockedExchange(&g_pendingCmd, g_fpsCap == 30 ? '3' : '6');
        viewer_toast(g_fpsCap == 30 ? L"Stream Cap: 30 FPS" : L"Stream Cap: 60 FPS");
        break;
    case IDC_V_HUD:
        g_showHud = !g_showHud;
        break;
    case IDC_V_AUDIO: {
        LONG next = InterlockedCompareExchange(&g_pcAudioOn, 0, 0) ? 0 : 1;
        InterlockedExchange(&g_pcAudioOn, next);
        viewer_toast(next ? L"PC USB Audio: ON" : L"PC USB Audio: OFF");
        break;
    }
    case IDC_V_MUTEHH:
        InterlockedExchange(&g_audioCmd, 'm');
        viewer_toast(L"Toggled RS-97 Plus Speaker Mute");
        break;
    case IDC_V_BL:
        InterlockedExchange(&g_pendingCmd, 'B');
        viewer_toast(L"Toggled RS-97 Plus Backlight");
        break;
    case IDC_V_SHOT:
        viewer_save_screenshot();
        break;
    case IDC_V_FULL:
        toggle_viewer_fullscreen(hwnd);
        break;
    }
    viewer_refresh_toolbar_labels(hwnd);
    SetFocus(hwnd);
    InvalidateRect(hwnd, NULL, FALSE);
}

static LRESULT CALLBACK viewer_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        apply_dark_titlebar(hwnd);
        struct { int id; const wchar_t *txt; int w; } btns[] = {
            { IDC_V_ASPECT, L"Aspect: 4:3",  84 },
            { IDC_V_FILTER, L"Scale: Sharp", 88 },
            { IDC_V_CRT,    L"CRT: OFF",     68 },
            { IDC_V_MODE,   L"Mode: Fast",   82 },
            { IDC_V_FPS,    L"60 FPS",       58 },
            { IDC_V_HUD,    L"HUD: ON",      66 },
            { IDC_V_AUDIO,  L"Audio: ON",    78 },
            { IDC_V_MUTEHH, L"HH Spk: ON",   82 },
            { IDC_V_BL,     L"LCD: ON",      68 },
            { IDC_V_SHOT,   L"Shot",         52 },
            { IDC_V_FULL,   L"Fullscreen",   80 },
        };
        int x = 6;
        for (int i = 0; i < (int)(sizeof(btns)/sizeof(btns[0])); i++) {
            HWND b = CreateWindowW(L"BUTTON", btns[i].txt,
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                x, 6, btns[i].w, 26, hwnd, (HMENU)(intptr_t)btns[i].id, g_hInst, NULL);
            SendMessageW(b, WM_SETFONT, (WPARAM)g_fontUI, TRUE);
            x += btns[i].w + 5;
        }
        viewer_refresh_toolbar_labels(hwnd);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_AUDIO_STATUS:
        viewer_refresh_toolbar_labels(hwnd);
        return 0;
    case WM_COMMAND:
        viewer_handle_action(hwnd, LOWORD(wp));
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc;
        GetClientRect(hwnd, &rc);
        int topY = g_fullscreen ? 0 : VBAR_HEIGHT;
        if (!g_fullscreen) {
            RECT bar = { 0, 0, rc.right, VBAR_HEIGHT };
            FillRect(hdc, &bar, g_brBar);
        }
        int ww = rc.right - rc.left;
        int wh = rc.bottom - topY;
        if (ww <= 0 || wh <= 0) { EndPaint(hwnd, &ps); return 0; }

        /* Offscreen double-buffer for flicker-free video + scanlines + HUD */
        HDC memdc = CreateCompatibleDC(hdc);
        HBITMAP membmp = CreateCompatibleBitmap(hdc, ww, wh);
        HGDIOBJ oldbmp = SelectObject(memdc, membmp);
        RECT stageRc = { 0, 0, ww, wh };
        FillRect(memdc, &stageRc, (HBRUSH)GetStockObject(BLACK_BRUSH));

        EnterCriticalSection(&g_fbLock);
        BOOL bl_off = (g_fbFlags & FLAG_BL_OFF) != 0;
        if (g_rgb32 && g_fbW > 0 && g_fbH > 0) {
            int dx = 0, dy = 0, dw = ww, dh = wh;
            if (g_aspectMode == 0) {
                if (ww * 3 > wh * 4) { dh = wh; dw = (wh * 4) / 3; }
                else { dw = ww; dh = (ww * 3) / 4; }
                dx = (ww - dw) / 2; dy = (wh - dh) / 2;
            } else if (g_aspectMode == 1) {
                int effW = (g_fbW == 320 && g_fbH == 480) ? 640 : g_fbW;
                int sx = ww / effW, sy = wh / g_fbH;
                int sc = sx < sy ? sx : sy;
                if (sc < 1) sc = 1;
                dw = effW * sc; dh = g_fbH * sc;
                dx = (ww - dw) / 2; dy = (wh - dh) / 2;
            }

            BITMAPINFO bmi;
            memset(&bmi, 0, sizeof(bmi));
            bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth       = g_fbW;
            bmi.bmiHeader.biHeight      = -g_fbH;
            bmi.bmiHeader.biPlanes      = 1;
            bmi.bmiHeader.biBitCount    = 32;
            bmi.bmiHeader.biCompression = BI_RGB;

            SetStretchBltMode(memdc, g_smoothScale ? HALFTONE : COLORONCOLOR);
            StretchDIBits(memdc, dx, dy, dw, dh, 0, 0, g_fbW, g_fbH,
                          g_rgb32, &bmi, DIB_RGB_COLORS, SRCCOPY);

            if (g_scanlines) {
                HPEN pen = CreatePen(PS_SOLID, 1, RGB(0, 0, 0));
                HGDIOBJ op = SelectObject(memdc, pen);
                int step = dh / 240;
                if (step < 2) step = 2;
                for (int y = dy; y < dy + dh; y += step) {
                    MoveToEx(memdc, dx, y, NULL);
                    LineTo(memdc, dx + dw, y);
                }
                SelectObject(memdc, op);
                DeleteObject(pen);
            }

            if (g_showHud) {
                const wchar_t *src = (g_fbFlags & FLAG_IPU_SRC) ? L"IPU" : L"FB0";
                const wchar_t *enc = (g_fbEnc == ENC_DIRTY_PAL8_RLE) ? L"PAL8" :
                                     (g_fbEnc == ENC_DIRTY_RLE16 ? L"RLE16" : L"RAW");
                const wchar_t *aux = (g_fbFlags & FLAG_AUX_ENC) ? L" [AUX]" : L"";
                wchar_t aud[32] = L"";
                if (!InterlockedCompareExchange(&g_pcAudioOn, 0, 0)) wcscpy(aud, L" | AUD:OFF");
                else if (g_audRate > 0) swprintf(aud, 32, L" | AUD:%.1fk%ls", g_audRate / 1000.0, g_audCh == 1 ? L"M" : L"S");

                wchar_t hud[180];
                swprintf(hud, 180, L" %dx%d %ls %ls%ls | %.1f FPS | %.0f KB/s%ls | %ls ",
                         g_fbW, g_fbH, src, enc, aux, g_fpsVal, g_kbpsVal, aud,
                         bl_off ? L"BL:OFF" : L"BL:ON");
                HGDIOBJ of = SelectObject(memdc, g_fontMono);
                SIZE sz;
                GetTextExtentPoint32W(memdc, hud, lstrlenW(hud), &sz);
                RECT hr = { 10, 10, 10 + sz.cx + 12, 10 + sz.cy + 8 };
                FillRect(memdc, &hr, g_brBar);
                SetBkMode(memdc, TRANSPARENT);
                SetTextColor(memdc, RGB(56, 189, 248));
                TextOutW(memdc, 16, 14, hud, lstrlenW(hud));
                SelectObject(memdc, of);
            }
        } else {
            HGDIOBJ of = SelectObject(memdc, g_fontUI);
            SetTextColor(memdc, RGB(148, 163, 184));
            SetBkMode(memdc, TRANSPARENT);
            DrawTextW(memdc, L"Connecting to RS-97 Plus (169.254.1.1:9700)...",
                      -1, &stageRc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            SelectObject(memdc, of);
        }
        LeaveCriticalSection(&g_fbLock);

        if (g_toast[0] && (int)(g_toastUntil - GetTickCount()) > 0) {
            HGDIOBJ of = SelectObject(memdc, g_fontBold);
            SIZE sz;
            GetTextExtentPoint32W(memdc, g_toast, lstrlenW(g_toast), &sz);
            int rx = (ww - sz.cx - 24) / 2;
            int ry = wh - sz.cy - 28;
            RECT tr = { rx, ry, rx + sz.cx + 24, ry + sz.cy + 14 };
            FillRect(memdc, &tr, g_brCard);
            SetBkMode(memdc, TRANSPARENT);
            SetTextColor(memdc, RGB(248, 250, 252));
            TextOutW(memdc, rx + 12, ry + 7, g_toast, lstrlenW(g_toast));
            SelectObject(memdc, of);
        }

        BitBlt(hdc, 0, topY, ww, wh, memdc, 0, 0, SRCCOPY);
        SelectObject(memdc, oldbmp);
        DeleteObject(membmp);
        DeleteDC(memdc);
        EndPaint(hwnd, &ps);

        static BOOL last_bl = FALSE;
        if (bl_off != last_bl) {
            last_bl = bl_off;
            SetDlgItemTextW(hwnd, IDC_V_BL, bl_off ? L"LCD: OFF" : L"LCD: ON");
        }
        return 0;
    }
    case WM_LBUTTONDBLCLK:
        toggle_viewer_fullscreen(hwnd);
        return 0;
    case WM_KEYDOWN:
        if (wp == 'F' || wp == VK_F11) viewer_handle_action(hwnd, IDC_V_FULL);
        else if (wp == VK_ESCAPE && g_fullscreen) viewer_handle_action(hwnd, IDC_V_FULL);
        else if (wp == 'A') viewer_handle_action(hwnd, IDC_V_ASPECT);
        else if (wp == 'L') viewer_handle_action(hwnd, IDC_V_FILTER);
        else if (wp == 'C') viewer_handle_action(hwnd, IDC_V_CRT);
        else if (wp == 'D') viewer_handle_action(hwnd, IDC_V_MODE);
        else if (wp == 'H') viewer_handle_action(hwnd, IDC_V_HUD);
        else if (wp == 'U') viewer_handle_action(hwnd, IDC_V_AUDIO);
        else if (wp == 'M') viewer_handle_action(hwnd, IDC_V_MUTEHH);
        else if (wp == 'B') viewer_handle_action(hwnd, IDC_V_BL);
        else if (wp == 'S') viewer_handle_action(hwnd, IDC_V_SHOT);
        else if (wp == '3') { g_fpsCap = 30; InterlockedExchange(&g_pendingCmd, '3'); viewer_refresh_toolbar_labels(hwnd); viewer_toast(L"Stream Cap: 30 FPS"); }
        else if (wp == '6') { g_fpsCap = 60; InterlockedExchange(&g_pendingCmd, '6'); viewer_refresh_toolbar_labels(hwnd); viewer_toast(L"Stream Cap: 60 FPS"); }
        return 0;
    case WM_CLOSE:
        InterlockedExchange(&g_streamStop, 1);
        if (g_audioThread) { WaitForSingleObject(g_audioThread, 1500); CloseHandle(g_audioThread); g_audioThread = NULL; }
        if (g_streamThread) { WaitForSingleObject(g_streamThread, 1500); CloseHandle(g_streamThread); g_streamThread = NULL; }
        DestroyWindow(hwnd);
        g_hwndViewer = NULL;
        g_fullscreen = FALSE;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void open_viewer(void) {
    if (g_hwndViewer) {
        SetForegroundWindow(g_hwndViewer);
        return;
    }
    InterlockedExchange(&g_streamStop, 0);
    InterlockedExchange(&g_pendingCmd, 0);
    InterlockedExchange(&g_audioCmd, 0);
    InterlockedExchange(&g_pcAudioOn, 1);
    g_fastMode = TRUE;
    g_fpsCap = 60;
    g_hwndViewer = CreateWindowExW(
        0, L"RS97ViewerClass",
        L"RS-97 Plus — Live USB Video & Audio Out",
        WS_OVERLAPPEDWINDOW | WS_VISIBLE,
        CW_USEDEFAULT, CW_USEDEFAULT, 980, 760,
        NULL, NULL, g_hInst, NULL);
    g_streamThread = CreateThread(NULL, 0, stream_thread_proc, NULL, 0, NULL);
    g_audioThread  = CreateThread(NULL, 0, audio_thread_proc, NULL, 0, NULL);
}

/* ==================== Launcher Actions ==================== */
static void open_web_portal(void) {
    ShellExecuteW(NULL, L"open", L"http://169.254.1.1", NULL, NULL, SW_SHOWNORMAL);
}

static void open_self_console(const wchar_t *flag) {
    wchar_t exe[MAX_PATH];
    if (GetModuleFileNameW(NULL, exe, MAX_PATH) > 0) {
        ShellExecuteW(NULL, L"open", exe, flag, NULL, SW_SHOWNORMAL);
    }
}

/* ==================== Zero-Install E-Reader+ Studio Launcher ==================== */
static volatile LONG g_studioRunning = 0;
static wchar_t g_studioMsg[320] = L"";

static BOOL is_windows_arm64(void) {
    typedef BOOL (WINAPI *pIsWow64Process2)(HANDLE, USHORT *, USHORT *);
    HMODULE hk = GetModuleHandleW(L"kernel32.dll");
    if (hk) {
        pIsWow64Process2 fn = (pIsWow64Process2)(void *)GetProcAddress(hk, "IsWow64Process2");
        if (fn) {
            USHORT proc_m = 0, nat_m = 0;
            if (fn(GetCurrentProcess(), &proc_m, &nat_m)) {
                return (nat_m == 0xAA64 /* IMAGE_FILE_MACHINE_ARM64 */);
            }
        }
    }
    SYSTEM_INFO si;
    GetNativeSystemInfo(&si);
    return (si.wProcessorArchitecture == 12 /* PROCESSOR_ARCHITECTURE_ARM64 */);
}

static BOOL file_exists_nonempty(const wchar_t *p) {
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(p, GetFileExInfoStandard, &fad)) return FALSE;
    return !(fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
           (fad.nFileSizeHigh > 0 || fad.nFileSizeLow > 0);
}

static DWORD WINAPI studio_launch_thread_proc(LPVOID arg) {
    (void)arg;
    BOOL ok = FALSE;
    char *body = NULL;
    size_t blen = 0;
    int code = win_http_request("GET", "/api/status", &body, &blen, 4000);
    if (code != 200 || !body || !json_get_bool(body, "has_ereader_studio", FALSE)) {
        free(body);
        wcscpy(g_studioMsg,
               L"E-Reader+ Studio is not staged on your RS-97 Plus yet.\n\n"
               L"Open E-Reader+ once on the handheld so it stages Studio to SD, then try again.");
        InterlockedExchange(&g_studioRunning, 0);
        if (g_hwndLauncher) PostMessageW(g_hwndLauncher, WM_STUDIO_DONE, 0, 0);
        return 0;
    }

    char rver[64] = "1";
    json_get_str(body, "ereader_studio_ver", rver, sizeof(rver));
    if (!rver[0]) strcpy(rver, "1");
    free(body);

    wchar_t localApp[MAX_PATH] = L".";
    GetEnvironmentVariableW(L"LOCALAPPDATA", localApp, MAX_PATH);
    wchar_t dockDir[MAX_PATH], studioDir[MAX_PATH], ttsDir[MAX_PATH], verFile[MAX_PATH], exePath[MAX_PATH];
    swprintf(dockDir,   MAX_PATH, L"%ls\\RS97Dock", localApp);
    swprintf(studioDir, MAX_PATH, L"%ls\\ereader-studio", dockDir);
    swprintf(ttsDir,    MAX_PATH, L"%ls\\tts", studioDir);
    swprintf(verFile,   MAX_PATH, L"%ls\\version.txt", studioDir);
    CreateDirectoryW(dockDir, NULL);
    CreateDirectoryW(studioDir, NULL);
    CreateDirectoryW(ttsDir, NULL);

    BOOL arm64 = is_windows_arm64();
    const char *bin_rel = arm64 ? "ereader-baker-win-arm64.exe" : "ereader-baker-win-x64.exe";
    const wchar_t *bin_w = arm64 ? L"ereader-baker-win-arm64.exe" : L"ereader-baker-win-x64.exe";
    swprintf(exePath, MAX_PATH, L"%ls\\%ls", studioDir, bin_w);

    char lver[64] = "";
    FILE *vf = _wfopen(verFile, L"rb");
    if (vf) {
        size_t n = fread(lver, 1, sizeof(lver) - 1, vf);
        fclose(vf);
        while (n > 0 && (lver[n - 1] == '\n' || lver[n - 1] == '\r' || lver[n - 1] == ' ')) lver[--n] = 0;
    }

    struct { const char *rel; wchar_t dst[MAX_PATH]; BOOL is_tts; } files[6];
    files[0].rel = bin_rel;                     wcscpy(files[0].dst, exePath);                                               files[0].is_tts = FALSE;
    files[1].rel = "default_pronunciations.txt"; swprintf(files[1].dst, MAX_PATH, L"%ls\\default_pronunciations.txt", studioDir); files[1].is_tts = FALSE;
    files[2].rel = "tts/nano_edge.ne8";         swprintf(files[2].dst, MAX_PATH, L"%ls\\nano_edge.ne8", ttsDir);             files[2].is_tts = TRUE;
    files[3].rel = "tts/nano_voices.bin";       swprintf(files[3].dst, MAX_PATH, L"%ls\\nano_voices.bin", ttsDir);           files[3].is_tts = TRUE;
    files[4].rel = "tts/nano_lex_us.bin";       swprintf(files[4].dst, MAX_PATH, L"%ls\\nano_lex_us.bin", ttsDir);           files[4].is_tts = TRUE;
    files[5].rel = "tts/nano_lex_gb.bin";       swprintf(files[5].dst, MAX_PATH, L"%ls\\nano_lex_gb.bin", ttsDir);           files[5].is_tts = TRUE;

    BOOL need_sync = (strcmp(lver, rver) != 0);
    for (int i = 0; i < 6 && !need_sync; i++) {
        if (!file_exists_nonempty(files[i].dst)) need_sync = TRUE;
    }

    BOOL dl_ok = TRUE;
    if (need_sync) {
        for (int i = 0; i < 6; i++) {
            if (files[i].is_tts && file_exists_nonempty(files[i].dst)) continue;
            if (g_lblTelem) {
                wchar_t msg[160];
                swprintf(msg, 160, L"Pulling E-Reader+ Studio from RS-97 (%d/6)...", i + 1);
                SetWindowTextW(g_lblTelem, msg);
            }
            char enc[256], url[384];
            win_url_encode(files[i].rel, enc, sizeof(enc));
            snprintf(url, sizeof(url), "/api/studio/file?name=%s", enc);
            if (win_http_download_file(url, files[i].dst, NULL, NULL, NULL) != 0) {
                dl_ok = FALSE;
                break;
            }
        }
        if (dl_ok) {
            FILE *wf = _wfopen(verFile, L"wb");
            if (wf) { fprintf(wf, "%s\n", rver); fclose(wf); }
        }
    }

    if (!dl_ok) {
        wcscpy(g_studioMsg, L"Failed downloading E-Reader+ Studio from RS-97 Plus. Check USB connection.");
    } else {
        wchar_t cmdline[MAX_PATH * 3];
        swprintf(cmdline, MAX_PATH * 3, L"\"%ls\" studio --assets \"%ls\" --host 169.254.1.1", exePath, ttsDir);
        STARTUPINFOW si;
        PROCESS_INFORMATION pi;
        memset(&si, 0, sizeof(si));
        memset(&pi, 0, sizeof(pi));
        si.cb = sizeof(si);
        if (CreateProcessW(NULL, cmdline, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, studioDir, &si, &pi)) {
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
            ok = TRUE;
        } else {
            wcscpy(g_studioMsg, L"Failed to start E-Reader+ Studio process.");
        }
    }

    InterlockedExchange(&g_studioRunning, 0);
    if (g_hwndLauncher) PostMessageW(g_hwndLauncher, WM_STUDIO_DONE, (WPARAM)ok, 0);
    return 0;
}

static void start_ereader_studio(void) {
    if (InterlockedCompareExchange(&g_studioRunning, 1, 0) != 0) return;
    if (g_lblTelem) SetWindowTextW(g_lblTelem, L"Launching E-Reader+ Studio from RS-97 Plus...");
    HANDLE th = CreateThread(NULL, 0, studio_launch_thread_proc, NULL, 0, NULL);
    if (th) CloseHandle(th);
    else InterlockedExchange(&g_studioRunning, 0);
}

static void toggle_backlight_oneshot(void) {
    int s = win_connect_timeout(RS97_IP, STREAM_PORT, 1000);
    if (s >= 0) {
        char cmd = 'b';
        unsigned char st = 0;
        send((SOCKET)s, &cmd, 1, 0);
        if (recv((SOCKET)s, (char *)&st, 1, 0) == 1 && g_btnBl) {
            SetWindowTextW(g_btnBl, st ? L"Handheld LCD: OFF" : L"Handheld LCD: ON");
        }
        closesocket((SOCKET)s);
    }
}

static void toggle_mute_oneshot(void) {
    int s = win_connect_timeout(RS97_IP, STREAM_PORT, 1000);
    if (s >= 0) {
        char cmd = 'm';
        unsigned char st = 0;
        send((SOCKET)s, &cmd, 1, 0);
        if (recv((SOCKET)s, (char *)&st, 1, 0) == 1 && g_btnMute) {
            SetWindowTextW(g_btnMute, st ? L"HH Speaker: MUTED" : L"HH Speaker: ON");
        }
        closesocket((SOCKET)s);
    }
}

static BOOL is_startup_enabled(void) {
    HKEY hk = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                      0, KEY_READ, &hk) != ERROR_SUCCESS)
        return FALSE;
    DWORD type = 0, cb = 0;
    LONG rc = RegQueryValueExW(hk, L"RS97PlusDock", NULL, &type, NULL, &cb);
    RegCloseKey(hk);
    return (rc == ERROR_SUCCESS);
}

/* Copies exe to %LOCALAPPDATA%\RS97Dock\rs97-dock.exe so Start-with-Windows works even when RS97-DOCK isn't plugged in yet! */
static void set_startup_enabled(BOOL enable) {
    HKEY hk = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                      0, KEY_SET_VALUE, &hk) != ERROR_SUCCESS)
        return;
    if (enable) {
        wchar_t curExe[MAX_PATH], localApp[MAX_PATH], dstDir[MAX_PATH], dstExe[MAX_PATH], val[MAX_PATH + 32];
        if (GetModuleFileNameW(NULL, curExe, MAX_PATH) > 0) {
            if (GetEnvironmentVariableW(L"LOCALAPPDATA", localApp, MAX_PATH) > 0) {
                swprintf(dstDir, MAX_PATH, L"%ls\\RS97Dock", localApp);
                CreateDirectoryW(dstDir, NULL);
                swprintf(dstExe, MAX_PATH, L"%ls\\rs97-dock.exe", dstDir);
                if (_wcsicmp(curExe, dstExe) != 0) CopyFileW(curExe, dstExe, FALSE);
                wsprintfW(val, L"\"%ls\" --hidden", dstExe);
            } else {
                wsprintfW(val, L"\"%ls\" --hidden", curExe);
            }
            RegSetValueExW(hk, L"RS97PlusDock", 0, REG_SZ,
                           (const BYTE *)val, (DWORD)((lstrlenW(val) + 1) * sizeof(wchar_t)));
        }
    } else {
        RegDeleteValueW(hk, L"RS97PlusDock");
    }
    RegCloseKey(hk);
}

static void show_launcher(void) {
    ShowWindow(g_hwndLauncher, SW_SHOW);
    SetForegroundWindow(g_hwndLauncher);
}

static void show_tray_menu(HWND hwnd) {
    HMENU hMenu = CreatePopupMenu();
    AppendMenuW(hMenu, MF_STRING, IDM_OPEN_POPUP, L"Open RS-97 Dock Launcher");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(hMenu, MF_STRING, IDM_VIDEO_OUT,  L"Play on Big Screen (Video + Audio)");
    AppendMenuW(hMenu, MF_STRING, IDM_COMMANDER,  L"Dual-Pane File Commander");
    AppendMenuW(hMenu, MF_STRING, IDM_OPEN_WEB,   L"Open Web Dock (http://169.254.1.1)");
    AppendMenuW(hMenu, MF_STRING, IDM_OPEN_TERM,   L"Open Root Terminal");
    AppendMenuW(hMenu, MF_STRING, IDM_OPEN_AI,     L"Open Pocket AI Terminal");
    AppendMenuW(hMenu, MF_STRING, IDM_OPEN_STUDIO, L"Open E-Reader+ Studio (Audiobook Baker)");
    AppendMenuW(hMenu, MF_STRING, IDM_BACKUP,      L"Backup All Game Saves");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(hMenu, MF_STRING, IDM_QUIT,       L"Quit RS-97 Dock");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    TrackPopupMenu(hMenu, TPM_BOTTOMALIGN | TPM_LEFTALIGN, pt.x, pt.y, 0, hwnd, NULL);
    DestroyMenu(hMenu);
}

static void update_status_ui(BOOL online) {
    if (g_lblStatus) {
        SetWindowTextW(g_lblStatus, online
            ? L"CONNECTED  —  RS-97 Plus (169.254.1.1)"
            : L"WAITING FOR HANDHELD  —  Plug in USB & choose Charger");
    }
    if (g_lblTelem) {
        if (online && g_telem.clock_mhz > 0) {
            wchar_t tbuf[160];
            swprintf(tbuf, 160, L"CPU: %d MHz  |  Bat: %d%%%ls  |  RAM: %d/%d MB  |  %dx%d %ls",
                     g_telem.clock_mhz, g_telem.bat_pct, g_telem.charging ? L" (Chg)" : L"",
                     g_telem.mem_free, g_telem.mem_total, g_telem.w, g_telem.h,
                     g_telem.ipu ? L"IPU" : L"FB0");
            SetWindowTextW(g_lblTelem, tbuf);
        } else if (online) {
            SetWindowTextW(g_lblTelem, L"RS-97 Plus online — ready for Big Screen, Files & Terminals");
        } else {
            SetWindowTextW(g_lblTelem, L"Connect USB cable in Charger mode — dock auto-pops up");
        }
    }
    if (online && g_btnBl)
        SetWindowTextW(g_btnBl, g_telem.bl_off ? L"Handheld LCD: OFF" : L"Handheld LCD: ON");
    if (online && g_btnMute)
        SetWindowTextW(g_btnMute, g_telem.spk_muted ? L"HH Speaker: MUTED" : L"HH Speaker: ON");

    int ids[] = { IDC_BTN_VIDEO, IDC_BTN_CMD, IDC_BTN_WEB, IDC_BTN_TERM,
                  IDC_BTN_AI, IDC_BTN_STUDIO, IDC_BTN_BACKUP, IDC_BTN_BL, IDC_BTN_MUTE };
    for (int i = 0; i < (int)(sizeof(ids)/sizeof(ids[0])); i++) {
        HWND b = GetDlgItem(g_hwndLauncher, ids[i]);
        if (b) EnableWindow(b, online);
    }

    wcscpy(g_nid.szTip, online ? L"RS-97 Plus Dock (Connected)" : L"RS-97 Plus Dock (Waiting...)");
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

/* Custom modern dark-mode button renderer */
static void draw_dark_button(DRAWITEMSTRUCT *dis) {
    BOOL pressed  = (dis->itemState & ODS_SELECTED) != 0;
    BOOL disabled = (dis->itemState & ODS_DISABLED) != 0;
    BOOL primary  = (dis->CtlID == IDC_BTN_VIDEO);

    COLORREF bg = primary ? (pressed ? RGB(3, 105, 161) : RGB(2, 132, 199))
                          : (pressed ? RGB(30, 50, 84)  : RGB(23, 37, 62));
    COLORREF bd = primary ? RGB(56, 189, 248) : RGB(51, 65, 85);
    COLORREF fg = disabled ? RGB(100, 116, 139) : RGB(248, 250, 252);
    if (disabled) { bg = RGB(18, 28, 46); bd = RGB(30, 41, 59); }

    HBRUSH br = CreateSolidBrush(bg);
    HPEN pen = CreatePen(PS_SOLID, 1, bd);
    HGDIOBJ ob = SelectObject(dis->hDC, br);
    HGDIOBJ op = SelectObject(dis->hDC, pen);
    RoundRect(dis->hDC, dis->rcItem.left, dis->rcItem.top, dis->rcItem.right, dis->rcItem.bottom, 10, 10);
    SelectObject(dis->hDC, ob);
    SelectObject(dis->hDC, op);
    DeleteObject(br);
    DeleteObject(pen);

    wchar_t txt[128];
    GetWindowTextW(dis->hwndItem, txt, 128);
    HGDIOBJ of = SelectObject(dis->hDC, primary ? g_fontBold : g_fontUI);
    SetBkMode(dis->hDC, TRANSPARENT);
    SetTextColor(dis->hDC, fg);
    DrawTextW(dis->hDC, txt, -1, &dis->rcItem, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(dis->hDC, of);
}

static LRESULT CALLBACK launcher_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        apply_dark_titlebar(hwnd);
        int x = 18, w = 404, half = 197;

        HWND title = CreateWindowW(L"STATIC", L"RS-97 Plus USB Dock",
                                   WS_CHILD | WS_VISIBLE, x, 14, w, 26, hwnd, NULL, g_hInst, NULL);
        SendMessageW(title, WM_SETFONT, (WPARAM)g_fontTitle, TRUE);

        g_lblStatus = CreateWindowW(L"STATIC", L"WAITING FOR HANDHELD...",
                                    WS_CHILD | WS_VISIBLE, x, 42, w, 20, hwnd, (HMENU)IDC_STATUS, g_hInst, NULL);
        SendMessageW(g_lblStatus, WM_SETFONT, (WPARAM)g_fontBold, TRUE);

        g_lblTelem = CreateWindowW(L"STATIC", L"Connect USB cable in Charger mode",
                                   WS_CHILD | WS_VISIBLE, x, 64, w, 20, hwnd, (HMENU)IDC_TELEM, g_hInst, NULL);
        SendMessageW(g_lblTelem, WM_SETFONT, (WPARAM)g_fontUI, TRUE);

        HWND b;
        b = CreateWindowW(L"BUTTON", L"Play on Big Screen  (60 FPS Video + USB Audio)",
                          WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, x, 96, w, 44, hwnd, (HMENU)IDC_BTN_VIDEO, g_hInst, NULL);
        b = CreateWindowW(L"BUTTON", L"Dual-Pane File Commander",
                          WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, x, 148, half, 38, hwnd, (HMENU)IDC_BTN_CMD, g_hInst, NULL);
        b = CreateWindowW(L"BUTTON", L"Open Web Dock (Browser)",
                          WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, x + half + 10, 148, half, 38, hwnd, (HMENU)IDC_BTN_WEB, g_hInst, NULL);
        b = CreateWindowW(L"BUTTON", L"Root Terminal (Telnet)",
                          WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, x, 194, half, 38, hwnd, (HMENU)IDC_BTN_TERM, g_hInst, NULL);
        b = CreateWindowW(L"BUTTON", L"Pocket AI Terminal",
                          WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, x + half + 10, 194, half, 38, hwnd, (HMENU)IDC_BTN_AI, g_hInst, NULL);
        b = CreateWindowW(L"BUTTON", L"E-Reader+ Studio",
                          WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, x, 240, half, 36, hwnd, (HMENU)IDC_BTN_STUDIO, g_hInst, NULL);
        b = CreateWindowW(L"BUTTON", L"Backup All Saves (.tgz)",
                          WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, x + half + 10, 240, half, 36, hwnd, (HMENU)IDC_BTN_BACKUP, g_hInst, NULL);
        g_btnBl = CreateWindowW(L"BUTTON", L"Handheld LCD: ON",
                                WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, x, 284, half, 36, hwnd, (HMENU)IDC_BTN_BL, g_hInst, NULL);
        g_btnMute = CreateWindowW(L"BUTTON", L"HH Speaker: ON",
                                  WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, x + half + 10, 284, half, 36, hwnd, (HMENU)IDC_BTN_MUTE, g_hInst, NULL);

        g_chkAuto = CreateWindowW(L"BUTTON", L"Auto-popup when RS-97 Plus connects",
                                  WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                  x, 330, w, 22, hwnd, (HMENU)IDC_CHK_AUTO, g_hInst, NULL);
        SendMessageW(g_chkAuto, WM_SETFONT, (WPARAM)g_fontUI, TRUE);
        SendMessageW(g_chkAuto, BM_SETCHECK, BST_CHECKED, 0);

        g_chkStartup = CreateWindowW(L"BUTTON", L"Start with Windows (auto-installs to AppData)",
                                     WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                     x, 356, w, 22, hwnd, (HMENU)IDC_CHK_STARTUP, g_hInst, NULL);
        SendMessageW(g_chkStartup, WM_SETFONT, (WPARAM)g_fontUI, TRUE);
        SendMessageW(g_chkStartup, BM_SETCHECK, is_startup_enabled() ? BST_CHECKED : BST_UNCHECKED, 0);

        b = CreateWindowW(L"BUTTON", L"Minimize to System Tray",
                          WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, x, 388, w, 34, hwnd, (HMENU)IDC_BTN_HIDE, g_hInst, NULL);
        (void)b;

        SetTimer(hwnd, ID_TIMER_POLL, 2000, NULL);
        return 0;
    }
    case WM_DRAWITEM:
        draw_dark_button((DRAWITEMSTRUCT *)lp);
        return TRUE;
    case WM_CTLCOLORSTATIC: {
        HDC hdc = (HDC)wp;
        int id = GetDlgCtrlID((HWND)lp);
        SetBkColor(hdc, RGB(15, 23, 42));
        if (id == IDC_STATUS) SetTextColor(hdc, g_online ? RGB(74, 222, 128) : RGB(251, 191, 36));
        else if (id == IDC_TELEM) SetTextColor(hdc, RGB(148, 163, 184));
        else SetTextColor(hdc, RGB(248, 250, 252));
        return (LRESULT)g_brBg;
    }
    case WM_CTLCOLORBTN:
        SetBkColor((HDC)wp, RGB(15, 23, 42));
        SetTextColor((HDC)wp, RGB(226, 232, 240));
        return (LRESULT)g_brBg;
    case WM_TIMER:
        if (wp == ID_TIMER_POLL && !g_pollRunning) {
            g_pollRunning = TRUE;
            HANDLE th = CreateThread(NULL, 0, poll_thread_proc, NULL, 0, NULL);
            if (th) CloseHandle(th);
            else g_pollRunning = FALSE;
        }
        return 0;
    case WM_POLL_RESULT: {
        BOOL now_online = (BOOL)wp;
        g_pollRunning = FALSE;
        BOOL just_connected = (!g_online && now_online);
        g_online = now_online;
        update_status_ui(g_online);
        if (just_connected && g_autoPopup) show_launcher();
        return 0;
    }
    case WM_STUDIO_DONE:
        update_status_ui(g_online);
        if (!wp && g_studioMsg[0]) {
            MessageBoxW(hwnd, g_studioMsg, L"E-Reader+ Studio", MB_OK | MB_ICONINFORMATION);
        }
        return 0;
    case WM_BACKUP_DONE:
        if (wp) {
            wchar_t msg[360];
            swprintf(msg, 360, L"Saved all game & E-Reader saves to:\n%ls", g_bkCtx.saved_path);
            MessageBoxW(hwnd, msg, L"Backup Complete", MB_OK | MB_ICONINFORMATION);
            wchar_t dir[MAX_PATH];
            wcsncpy(dir, g_bkCtx.saved_path, MAX_PATH - 1);
            wchar_t *sl = wcsrchr(dir, L'\\');
            if (sl) *sl = L'\0';
            ShellExecuteW(NULL, L"open", dir, NULL, NULL, SW_SHOWNORMAL);
        } else {
            MessageBoxW(hwnd, L"Save backup failed. Check USB connection.", L"Backup Error", MB_OK | MB_ICONERROR);
        }
        return 0;
    case WM_TRAYICON:
        if (lp == WM_LBUTTONUP || lp == WM_LBUTTONDBLCLK) show_launcher();
        else if (lp == WM_RBUTTONUP) show_tray_menu(hwnd);
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDM_OPEN_POPUP: show_launcher(); break;
        case IDC_BTN_VIDEO: case IDM_VIDEO_OUT: open_viewer(); break;
        case IDC_BTN_CMD:   case IDM_COMMANDER: open_commander(); break;
        case IDC_BTN_WEB:   case IDM_OPEN_WEB:  open_web_portal(); break;
        case IDC_BTN_TERM:  case IDM_OPEN_TERM: open_self_console(L"--telnet"); break;
        case IDC_BTN_AI:    case IDM_OPEN_AI:     open_self_console(L"--ai"); break;
        case IDC_BTN_STUDIO: case IDM_OPEN_STUDIO: start_ereader_studio(); break;
        case IDC_BTN_BACKUP: case IDM_BACKUP:     start_backup_saves(hwnd); break;
        case IDC_BTN_BL:    toggle_backlight_oneshot(); break;
        case IDC_BTN_MUTE:  toggle_mute_oneshot(); break;
        case IDC_BTN_HIDE:  ShowWindow(hwnd, SW_HIDE); break;
        case IDC_CHK_AUTO:  g_autoPopup = (SendMessageW(g_chkAuto, BM_GETCHECK, 0, 0) == BST_CHECKED); break;
        case IDC_CHK_STARTUP:
            set_startup_enabled(SendMessageW(g_chkStartup, BM_GETCHECK, 0, 0) == BST_CHECKED);
            break;
        case IDM_QUIT:
            if (g_hwndViewer) SendMessageW(g_hwndViewer, WM_CLOSE, 0, 0);
            if (g_cmd.hwnd) SendMessageW(g_cmd.hwnd, WM_CLOSE, 0, 0);
            Shell_NotifyIconW(NIM_DELETE, &g_nid);
            PostQuitMessage(0);
            break;
        }
        return 0;
    case WM_CLOSE:
        ShowWindow(hwnd, SW_HIDE);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE hPrev, LPWSTR lpCmd, int nShow) {
    (void)hPrev; (void)nShow;
    g_hInst = hInst;

    /* Built-in native VT100 terminal child modes (zero external ssh/telnet dependencies!) */
    if (lpCmd && wcsstr(lpCmd, L"--telnet") != NULL) return run_builtin_telnet_console(0);
    if (lpCmd && wcsstr(lpCmd, L"--ai") != NULL)     return run_builtin_telnet_console(1);

    HANDLE hMutex = CreateMutexW(NULL, TRUE, L"Local\\RS97PlusDockSingleInstance");
    if (hMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND existing = FindWindowW(L"RS97LauncherClass", NULL);
        if (existing) { ShowWindow(existing, SW_SHOW); SetForegroundWindow(existing); }
        CloseHandle(hMutex);
        return 0;
    }

    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_LISTVIEW_CLASSES | ICC_PROGRESS_CLASS };
    InitCommonControlsEx(&icc);

    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    InitializeCriticalSection(&g_fbLock);

    g_brBg   = CreateSolidBrush(RGB(15, 23, 42));
    g_brCard = CreateSolidBrush(RGB(23, 37, 62));
    g_brBar  = CreateSolidBrush(RGB(11, 18, 32));
    g_fontUI    = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    g_fontBold  = CreateFontW(-14, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    g_fontTitle = CreateFontW(-20, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    g_fontMono  = CreateFontW(-14, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Consolas");

    WNDCLASSW wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc   = launcher_wnd_proc;
    wc.hInstance     = hInst;
    wc.hCursor       = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = g_brBg;
    wc.lpszClassName = L"RS97LauncherClass";
    RegisterClassW(&wc);

    WNDCLASSW vwc;
    memset(&vwc, 0, sizeof(vwc));
    vwc.style         = CS_DBLCLKS;
    vwc.lpfnWndProc   = viewer_wnd_proc;
    vwc.hInstance     = hInst;
    vwc.hCursor       = LoadCursorW(NULL, IDC_ARROW);
    vwc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    vwc.lpszClassName = L"RS97ViewerClass";
    RegisterClassW(&vwc);

    g_hwndLauncher = CreateWindowExW(
        0, L"RS97LauncherClass", L"RS-97 Plus USB Dock v2.0",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, 456, 472,
        NULL, NULL, hInst, NULL);

    memset(&g_nid, 0, sizeof(g_nid));
    g_nid.cbSize           = sizeof(g_nid);
    g_nid.hWnd             = g_hwndLauncher;
    g_nid.uID              = 1;
    g_nid.uFlags           = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAYICON;
    g_nid.hIcon            = LoadIconW(NULL, IDI_APPLICATION);
    wcscpy(g_nid.szTip, L"RS-97 Plus Dock");
    Shell_NotifyIconW(NIM_ADD, &g_nid);

    update_status_ui(FALSE);
    BOOL start_hidden = (lpCmd && wcsstr(lpCmd, L"--hidden") != NULL);
    if (!start_hidden) show_launcher();

    g_pollRunning = TRUE;
    HANDLE th = CreateThread(NULL, 0, poll_thread_proc, NULL, 0, NULL);
    if (th) CloseHandle(th);
    else g_pollRunning = FALSE;

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    DeleteCriticalSection(&g_fbLock);
    free(g_rgb32);
    DeleteObject(g_fontUI); DeleteObject(g_fontBold); DeleteObject(g_fontTitle); DeleteObject(g_fontMono);
    DeleteObject(g_brBg); DeleteObject(g_brCard); DeleteObject(g_brBar);
    WSACleanup();
    if (hMutex) CloseHandle(hMutex);
    return 0;
}
