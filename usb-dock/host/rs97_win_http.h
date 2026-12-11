/*
 * rs97_win_http.h — Zero-dependency WinSock HTTP/1.1 client, minimal JSON helpers,
 * and built-in VT100 Telnet / Pocket AI console runner for RS-97 Plus Windows Dock.
 */
#ifndef RS97_WIN_HTTP_H
#define RS97_WIN_HTTP_H

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef RS97_IP
#define RS97_IP "169.254.1.1"
#endif

static int win_connect_timeout(const char *ip, int port, int timeout_ms) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return -1;

    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port   = htons((u_short)port);
    addr.sin_addr.s_addr = inet_addr(ip);
    connect(s, (struct sockaddr *)&addr, sizeof(addr));

    fd_set wfds;
    FD_ZERO(&wfds);
    FD_SET(s, &wfds);
    struct timeval tv;
    tv.tv_sec  = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;

    if (select(0, NULL, &wfds, NULL, &tv) <= 0) {
        closesocket(s);
        return -1;
    }
    int err = 0, elen = sizeof(err);
    getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&err, &elen);
    if (err != 0) {
        closesocket(s);
        return -1;
    }

    nb = 0;
    ioctlsocket(s, FIONBIO, &nb);
    DWORD rcvto = 5000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&rcvto, sizeof(rcvto));
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
    return (int)s;
}

static int win_send_all(SOCKET s, const void *buf, size_t len) {
    const char *p = (const char *)buf;
    while (len > 0) {
        int n = send(s, p, (int)(len > 65536 ? 65536 : len), 0);
        if (n <= 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static void win_url_encode(const char *src, char *dst, size_t dst_sz) {
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    while (*src && o + 4 < dst_sz) {
        unsigned char c = (unsigned char)*src++;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '/' || c == '-' || c == '_' || c == '.' || c == '~') {
            dst[o++] = (char)c;
        } else {
            dst[o++] = '%';
            dst[o++] = hex[c >> 4];
            dst[o++] = hex[c & 15];
        }
    }
    dst[o] = '\0';
}

/* Simple HTTP GET or POST returning heap-allocated body (caller frees). Returns HTTP status or -1. */
static int win_http_request(const char *method, const char *path,
                            char **out_body, size_t *out_len, int timeout_ms) {
    if (out_body) *out_body = NULL;
    if (out_len) *out_len = 0;

    int si = win_connect_timeout(RS97_IP, 80, timeout_ms);
    if (si < 0) return -1;
    SOCKET s = (SOCKET)si;
    DWORD to = (DWORD)(timeout_ms > 2000 ? timeout_ms : 2000);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&to, sizeof(to));

    char req[1280];
    int rlen = snprintf(req, sizeof(req),
        "%s %s HTTP/1.1\r\n"
        "Host: " RS97_IP "\r\n"
        "Content-Length: 0\r\n"
        "Connection: close\r\n\r\n",
        method, path);
    if (win_send_all(s, req, (size_t)rlen) < 0) {
        closesocket(s);
        return -1;
    }

    size_t cap = 16384, used = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) { closesocket(s); return -1; }
    for (;;) {
        if (used + 4096 >= cap) {
            if (cap >= 4 * 1024 * 1024) break;
            cap *= 2;
            char *nb = (char *)realloc(buf, cap);
            if (!nb) { free(buf); closesocket(s); return -1; }
            buf = nb;
        }
        int n = recv(s, buf + used, (int)(cap - used - 1), 0);
        if (n <= 0) break;
        used += (size_t)n;
    }
    closesocket(s);
    buf[used] = '\0';

    char *hdr_end = strstr(buf, "\r\n\r\n");
    if (!hdr_end) { free(buf); return -1; }
    int code = 0;
    sscanf(buf, "HTTP/%*d.%*d %d", &code);
    char *body = hdr_end + 4;
    size_t blen = used - (size_t)(body - buf);
    if (out_body) {
        char *copy = (char *)malloc(blen + 1);
        if (!copy) { free(buf); return -1; }
        memcpy(copy, body, blen);
        copy[blen] = '\0';
        *out_body = copy;
        if (out_len) *out_len = blen;
    }
    free(buf);
    return code;
}

typedef void (*win_xfer_cb)(uint64_t done, uint64_t total, void *ctx);

/* Stream HTTP GET directly to a local file (for /api/file and /api/backup) */
static int win_http_download_file(const char *http_path, const wchar_t *local_path,
                                  win_xfer_cb cb, void *ctx, volatile LONG *cancel_flag) {
    int si = win_connect_timeout(RS97_IP, 80, 5000);
    if (si < 0) return -1;
    SOCKET s = (SOCKET)si;
    DWORD to = 30000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&to, sizeof(to));

    char req[1280];
    int rlen = snprintf(req, sizeof(req),
        "GET %s HTTP/1.1\r\nHost: " RS97_IP "\r\nConnection: close\r\n\r\n", http_path);
    if (win_send_all(s, req, (size_t)rlen) < 0) { closesocket(s); return -1; }

    char hdr[4096];
    size_t hgot = 0;
    char *hend = NULL;
    while (hgot + 1 < sizeof(hdr)) {
        int n = recv(s, hdr + hgot, (int)(sizeof(hdr) - 1 - hgot), 0);
        if (n <= 0) break;
        hgot += (size_t)n;
        hdr[hgot] = '\0';
        hend = strstr(hdr, "\r\n\r\n");
        if (hend) break;
    }
    if (!hend) { closesocket(s); return -1; }
    int code = 0;
    sscanf(hdr, "HTTP/%*d.%*d %d", &code);
    if (code != 200) { closesocket(s); return -1; }

    uint64_t total = 0;
    const char *p = hdr;
    while (p < hend) {
        if (_strnicmp(p, "Content-Length:", 15) == 0) {
            total = _strtoui64(p + 15, NULL, 10);
            break;
        }
        const char *nl = strstr(p, "\r\n");
        if (!nl) break;
        p = nl + 2;
    }

    HANDLE hf = CreateFileW(local_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) { closesocket(s); return -1; }

    uint64_t written = 0;
    size_t init_body = hgot - (size_t)((hend + 4) - hdr);
    if (init_body > 0) {
        DWORD w = 0;
        WriteFile(hf, hend + 4, (DWORD)init_body, &w, NULL);
        written += w;
    }

    char buf[32768];
    while (!cancel_flag || !InterlockedCompareExchange(cancel_flag, 0, 0)) {
        int n = recv(s, buf, sizeof(buf), 0);
        if (n <= 0) break;
        DWORD w = 0;
        if (!WriteFile(hf, buf, (DWORD)n, &w, NULL) || w != (DWORD)n) {
            CloseHandle(hf);
            closesocket(s);
            return -1;
        }
        written += w;
        if (cb) cb(written, total, ctx);
    }
    CloseHandle(hf);
    closesocket(s);
    if (cancel_flag && InterlockedCompareExchange(cancel_flag, 0, 0)) {
        DeleteFileW(local_path);
        return -2;
    }
    return 0;
}

/* Stream local file via HTTP POST /api/upload?path=... */
static int win_http_upload_file(const wchar_t *local_path, const char *remote_path,
                                win_xfer_cb cb, void *ctx, volatile LONG *cancel_flag) {
    HANDLE hf = CreateFileW(local_path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) return -1;
    LARGE_INTEGER fsz;
    if (!GetFileSizeEx(hf, &fsz)) { CloseHandle(hf); return -1; }
    uint64_t total = (uint64_t)fsz.QuadPart;

    int si = win_connect_timeout(RS97_IP, 80, 5000);
    if (si < 0) { CloseHandle(hf); return -1; }
    SOCKET s = (SOCKET)si;
    DWORD to = 30000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&to, sizeof(to));

    char enc[1024], hdr[1400];
    win_url_encode(remote_path, enc, sizeof(enc));
    int hlen = snprintf(hdr, sizeof(hdr),
        "POST /api/upload?path=%s HTTP/1.1\r\n"
        "Host: " RS97_IP "\r\n"
        "Content-Type: application/octet-stream\r\n"
        "Content-Length: %llu\r\n"
        "Connection: close\r\n\r\n",
        enc, (unsigned long long)total);
    if (win_send_all(s, hdr, (size_t)hlen) < 0) {
        CloseHandle(hf);
        closesocket(s);
        return -1;
    }

    char buf[32768];
    uint64_t sent = 0;
    int rc = 0;
    while (sent < total) {
        if (cancel_flag && InterlockedCompareExchange(cancel_flag, 0, 0)) { rc = -2; break; }
        DWORD r = 0;
        if (!ReadFile(hf, buf, sizeof(buf), &r, NULL) || r == 0) break;
        if (win_send_all(s, buf, r) < 0) { rc = -1; break; }
        sent += r;
        if (cb) cb(sent, total, ctx);
    }
    CloseHandle(hf);
    if (rc == 0) {
        char resp[512];
        int n = recv(s, resp, sizeof(resp) - 1, 0);
        if (n > 0) {
            resp[n] = '\0';
            int code = 0;
            sscanf(resp, "HTTP/%*d.%*d %d", &code);
            if (code != 200) rc = -1;
        }
    }
    closesocket(s);
    return rc;
}

/* Minimal JSON field readers for /api/status */
static int json_get_int(const char *json, const char *key, int defv) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = strstr(json, pat);
    if (!p) return defv;
    return atoi(p + strlen(pat));
}

static uint64_t json_get_u64(const char *json, const char *key, uint64_t defv) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = strstr(json, pat);
    if (!p) return defv;
    p += strlen(pat);
    while (*p == ' ') p++;
    if (*p < '0' || *p > '9') return defv;
    return (uint64_t)_strtoui64(p, NULL, 10);
}

static BOOL json_get_bool(const char *json, const char *key, BOOL defv) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = strstr(json, pat);
    if (!p) return defv;
    p += strlen(pat);
    while (*p == ' ') p++;
    if (strncmp(p, "true", 4) == 0) return TRUE;
    if (strncmp(p, "false", 5) == 0) return FALSE;
    return defv;
}

static void json_get_str(const char *json, const char *key, char *out, size_t out_sz) {
    out[0] = '\0';
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = strstr(json, pat);
    if (!p) return;
    p += strlen(pat);
    size_t o = 0;
    while (*p && *p != '"' && o + 1 < out_sz) {
        if (*p == '\\' && p[1]) p++;
        out[o++] = *p++;
    }
    out[o] = '\0';
}

/* ==================== Built-in Native Windows VT100 Telnet / Pocket AI Console ==================== */

typedef struct {
    SOCKET s;
    volatile LONG stop;
    int ai_mode;
} telnet_ctx_t;

static DWORD WINAPI telnet_rx_thread(LPVOID arg) {
    telnet_ctx_t *tc = (telnet_ctx_t *)arg;
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    unsigned char buf[4096], clean[4096];
    int auto_logged = 0;
    int auto_ai = 0;

    while (!InterlockedCompareExchange(&tc->stop, 0, 0)) {
        int n = recv(tc->s, (char *)buf, sizeof(buf), 0);
        if (n <= 0) break;
        int o = 0;
        for (int i = 0; i < n; i++) {
            if (buf[i] == 0xFF && i + 2 < n) {
                unsigned char cmd = buf[i + 1], opt = buf[i + 2];
                unsigned char rep[3] = { 0xFF, (cmd == 0xFD || cmd == 0xFE) ? 0xFC : 0xFE, opt };
                if (cmd == 0xFB && (opt == 1 || opt == 3)) rep[1] = 0xFD; /* DO ECHO / SGA */
                send(tc->s, (const char *)rep, 3, 0);
                i += 2;
                continue;
            }
            clean[o++] = buf[i];
        }
        if (o > 0) {
            DWORD w = 0;
            WriteConsoleA(hOut, clean, (DWORD)o, &w, NULL);
            if (!auto_logged) {
                clean[o < (int)sizeof(clean) ? o : (int)sizeof(clean) - 1] = '\0';
                if (strstr((const char *)clean, "login:")) {
                    auto_logged = 1;
                    const char *u = "root\r\n";
                    send(tc->s, u, (int)strlen(u), 0);
                }
            } else if (tc->ai_mode && !auto_ai) {
                clean[o < (int)sizeof(clean) ? o : (int)sizeof(clean) - 1] = '\0';
                if (strstr((const char *)clean, "# ")) {
                    auto_ai = 1;
                    const char *ai_cmd =
                        "clear; echo '=== RS-97 Plus Pocket AI Terminal ==='; "
                        "if [ -x /home/retrofw/.rsllm/rsllm ]; then "
                        "  M=$(ls /media/RETROFW/.rsllm/*.rsllm /home/retrofw/.rsllm/*.rsllm 2>/dev/null | head -n 1); "
                        "  if [ -n \"$M\" ]; then /home/retrofw/.rsllm/rsllm -m \"$M\" --chat --aux-split 40 --spec; "
                        "  else echo 'No .rsllm model found.'; fi; "
                        "else echo 'Pocket AI binary not found at /home/retrofw/.rsllm/rsllm'; fi\r\n";
                    send(tc->s, ai_cmd, (int)strlen(ai_cmd), 0);
                }
            }
        }
    }
    InterlockedExchange(&tc->stop, 1);
    return 0;
}

static int run_builtin_telnet_console(int ai_mode) {
    AllocConsole();
    SetConsoleTitleW(ai_mode ? L"RS-97 Plus — Pocket AI Terminal (169.254.1.1)"
                             : L"RS-97 Plus — Root Terminal (169.254.1.1)");

    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    HANDLE hIn  = GetStdHandle(STD_INPUT_HANDLE);
    DWORD outMode = 0, inMode = 0;
    if (GetConsoleMode(hOut, &outMode)) {
        SetConsoleMode(hOut, outMode | 0x0004 /* ENABLE_VIRTUAL_TERMINAL_PROCESSING */);
    }
    if (GetConsoleMode(hIn, &inMode)) {
        SetConsoleMode(hIn, (inMode & ~(ENABLE_ECHO_INPUT | ENABLE_LINE_INPUT | ENABLE_PROCESSED_INPUT))
                            | 0x0200 /* ENABLE_VIRTUAL_TERMINAL_INPUT */);
    }

    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);

    const char *banner = ai_mode
        ? "Connecting to RS-97 Plus Pocket AI (169.254.1.1:23)...\r\n"
        : "Connecting to RS-97 Plus Root Shell (169.254.1.1:23)...\r\n";
    DWORD w = 0;
    WriteConsoleA(hOut, banner, (DWORD)strlen(banner), &w, NULL);

    int si = win_connect_timeout(RS97_IP, 23, 3000);
    if (si < 0) {
        const char *err = "Could not connect to 169.254.1.1:23. Check USB cable & Charger mode.\r\nPress any key to close...\r\n";
        WriteConsoleA(hOut, err, (DWORD)strlen(err), &w, NULL);
        INPUT_RECORD ir;
        DWORD nr = 0;
        while (ReadConsoleInputA(hIn, &ir, 1, &nr)) {
            if (ir.EventType == KEY_EVENT && ir.Event.KeyEvent.bKeyDown) break;
        }
        WSACleanup();
        return 1;
    }

    telnet_ctx_t tc;
    tc.s = (SOCKET)si;
    tc.stop = 0;
    tc.ai_mode = ai_mode;
    DWORD rcvto = 0; /* blocking */
    setsockopt(tc.s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&rcvto, sizeof(rcvto));

    HANDLE hRx = CreateThread(NULL, 0, telnet_rx_thread, &tc, 0, NULL);

    while (!InterlockedCompareExchange(&tc.stop, 0, 0)) {
        if (WaitForSingleObject(hIn, 50) != WAIT_OBJECT_0) continue;
        INPUT_RECORD ir;
        DWORD nr = 0;
        if (!ReadConsoleInputA(hIn, &ir, 1, &nr) || nr == 0) continue;
        if (ir.EventType != KEY_EVENT || !ir.Event.KeyEvent.bKeyDown) continue;

        WORD vk = ir.Event.KeyEvent.wVirtualKeyCode;
        char ch = ir.Event.KeyEvent.uChar.AsciiChar;
        const char *seq = NULL;
        if (vk == VK_UP) seq = "\x1b[A";
        else if (vk == VK_DOWN) seq = "\x1b[B";
        else if (vk == VK_RIGHT) seq = "\x1b[C";
        else if (vk == VK_LEFT) seq = "\x1b[D";
        else if (vk == VK_HOME) seq = "\x1b[H";
        else if (vk == VK_END) seq = "\x1b[F";
        else if (vk == VK_DELETE) seq = "\x1b[3~";

        if (seq) {
            if (send(tc.s, seq, (int)strlen(seq), 0) <= 0) break;
        } else if (ch != 0) {
            if (ch == '\r') {
                if (send(tc.s, "\r\n", 2, 0) <= 0) break;
            } else {
                if (send(tc.s, &ch, 1, 0) <= 0) break;
            }
        }
    }

    InterlockedExchange(&tc.stop, 1);
    shutdown(tc.s, SD_BOTH);
    closesocket(tc.s);
    if (hRx) {
        WaitForSingleObject(hRx, 1000);
        CloseHandle(hRx);
    }
    WSACleanup();
    return 0;
}

#endif /* RS97_WIN_HTTP_H */
