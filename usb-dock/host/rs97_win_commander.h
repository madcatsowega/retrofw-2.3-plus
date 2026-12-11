/*
 * rs97_win_commander.h — Native Win32 Dual-Pane File Commander for RS-97 Plus
 * Left Pane: Windows Computer  <-->  Right Pane: RS-97 Plus (/api/{ls,file,upload,mkdir,rm})
 */
#ifndef RS97_WIN_COMMANDER_H
#define RS97_WIN_COMMANDER_H

#include <windows.h>
#include <commctrl.h>
#include <shlobj.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rs97_win_http.h"

#define WM_CMD_XFER_PROG  (WM_APP + 20)
#define WM_CMD_XFER_DONE  (WM_APP + 21)

#define IDC_CMD_L_HOME    3001
#define IDC_CMD_L_DL      3002
#define IDC_CMD_L_DESK    3003
#define IDC_CMD_L_DRIVES  3004
#define IDC_CMD_L_UP      3005
#define IDC_CMD_L_PATH    3006
#define IDC_CMD_L_LIST    3007

#define IDC_CMD_R_SD      3011
#define IDC_CMD_R_ROMS    3012
#define IDC_CMD_R_APPS    3013
#define IDC_CMD_R_HOME    3014
#define IDC_CMD_R_UP      3015
#define IDC_CMD_R_PATH    3016
#define IDC_CMD_R_LIST    3017

#define IDC_CMD_PUSH      3021
#define IDC_CMD_PULL      3022
#define IDC_CMD_MKDIR     3023
#define IDC_CMD_DEL       3024
#define IDC_CMD_REFRESH   3025
#define IDC_CMD_BACKUP    3026
#define IDC_CMD_CANCEL    3027
#define IDC_CMD_PBAR      3028
#define IDC_CMD_STATUS    3029

typedef struct {
    wchar_t name[260];
    BOOL is_dir;
    uint64_t size;
    uint64_t mtime; /* Unix epoch seconds */
} cmd_entry_t;

typedef struct {
    HWND hwnd;
    HWND l_path, l_list;
    HWND r_path, r_list;
    HWND btn_push, btn_pull, btn_mkdir, btn_del, btn_refresh, btn_backup, btn_cancel;
    HWND pbar, status;

    wchar_t local_cwd[MAX_PATH];
    BOOL    local_drives_mode;
    char    remote_cwd[512];
    int     active_side; /* 0 = left, 1 = right */

    cmd_entry_t *l_items;
    int l_count;
    cmd_entry_t *r_items;
    int r_count;

    int l_sort_col;  /* 0=Name, 1=Size, 2=Modified */
    int l_sort_desc;
    int r_sort_col;
    int r_sort_desc;

    BOOL dragging;
    int  drag_from;  /* 0 = left, 1 = right */

    HANDLE xfer_thread;
    volatile LONG xfer_cancel;
    BOOL xfer_busy;
    char xfer_status[256];
} commander_t;

static commander_t g_cmd;
extern HINSTANCE g_hInst;
extern HFONT g_fontUI;
extern HBRUSH g_brBg;
extern HBRUSH g_brCard;
extern void apply_dark_titlebar(HWND hwnd);
extern void start_backup_saves(HWND notify_hwnd);

static void fmt_size_w(uint64_t sz, wchar_t *out, size_t n) {
    if (sz >= (1ULL << 30)) swprintf(out, n, L"%.2f GB", (double)sz / (double)(1ULL << 30));
    else if (sz >= (1ULL << 20)) swprintf(out, n, L"%.2f MB", (double)sz / (double)(1ULL << 20));
    else if (sz >= 1024ULL) swprintf(out, n, L"%.1f KB", (double)sz / 1024.0);
    else swprintf(out, n, L"%llu B", (unsigned long long)sz);
}

static uint64_t filetime_to_unix(FILETIME ft) {
    uint64_t v = ((uint64_t)ft.dwHighDateTime << 32) | (uint64_t)ft.dwLowDateTime;
    const uint64_t EPOCH_DIFF = 116444736000000000ULL;
    return (v > EPOCH_DIFF) ? ((v - EPOCH_DIFF) / 10000000ULL) : 0ULL;
}

static void fmt_mtime_w(uint64_t unix_sec, wchar_t *out, size_t n) {
    if (unix_sec == 0) { out[0] = L'\0'; return; }
    uint64_t v = unix_sec * 10000000ULL + 116444736000000000ULL;
    FILETIME ft_utc, ft_loc;
    ft_utc.dwLowDateTime  = (DWORD)(v & 0xFFFFFFFFULL);
    ft_utc.dwHighDateTime = (DWORD)(v >> 32);
    SYSTEMTIME st;
    if (FileTimeToLocalFileTime(&ft_utc, &ft_loc) && FileTimeToSystemTime(&ft_loc, &st)) {
        swprintf(out, n, L"%04u-%02u-%02u %02u:%02u",
                 st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
    } else {
        out[0] = L'\0';
    }
}

static int g_sort_col = 0;
static int g_sort_desc = 0;

static int cmp_cmd_entry(const void *a, const void *b) {
    const cmd_entry_t *ea = (const cmd_entry_t *)a;
    const cmd_entry_t *eb = (const cmd_entry_t *)b;
    if (ea->is_dir != eb->is_dir) return eb->is_dir - ea->is_dir;
    int r = 0;
    if (g_sort_col == 1) {
        if (ea->size < eb->size) r = -1;
        else if (ea->size > eb->size) r = 1;
        else r = _wcsicmp(ea->name, eb->name);
    } else if (g_sort_col == 2) {
        if (ea->mtime < eb->mtime) r = -1;
        else if (ea->mtime > eb->mtime) r = 1;
        else r = _wcsicmp(ea->name, eb->name);
    } else {
        r = _wcsicmp(ea->name, eb->name);
    }
    return g_sort_desc ? -r : r;
}

static void cmd_update_sort_headers(HWND lv, int col, int desc) {
    static const wchar_t *base[3] = { L"Name", L"Size", L"Modified" };
    for (int i = 0; i < 3; i++) {
        wchar_t buf[32];
        if (i == col) swprintf(buf, 32, L"%ls %ls", base[i], desc ? L"\x25BC" : L"\x25B2");
        else wcscpy(buf, base[i]);
        LVCOLUMNW lvc;
        memset(&lvc, 0, sizeof(lvc));
        lvc.mask = LVCF_TEXT;
        lvc.pszText = buf;
        ListView_SetColumn(lv, i, &lvc);
    }
}

static void cmd_set_status(const wchar_t *msg) {
    if (g_cmd.status) SetWindowTextW(g_cmd.status, msg);
}

static void cmd_render_local(void) {
    if (g_cmd.local_drives_mode) return;
    if (g_cmd.l_count > 1 && g_cmd.l_items) {
        g_sort_col = g_cmd.l_sort_col;
        g_sort_desc = g_cmd.l_sort_desc;
        qsort(g_cmd.l_items, (size_t)g_cmd.l_count, sizeof(cmd_entry_t), cmp_cmd_entry);
    }
    cmd_update_sort_headers(g_cmd.l_list, g_cmd.l_sort_col, g_cmd.l_sort_desc);
    ListView_DeleteAllItems(g_cmd.l_list);
    int row = 0;
    {
        LVITEMW lvi;
        memset(&lvi, 0, sizeof(lvi));
        lvi.mask = LVIF_TEXT | LVIF_PARAM;
        lvi.iItem = row;
        lvi.lParam = -1;
        lvi.pszText = L".. (Up)";
        ListView_InsertItem(g_cmd.l_list, &lvi);
        ListView_SetItemText(g_cmd.l_list, row, 2, L"");
        row++;
    }
    for (int i = 0; i < g_cmd.l_count; i++) {
        cmd_entry_t *e = &g_cmd.l_items[i];
        wchar_t label[280], szs[32], dts[32];
        swprintf(label, 280, L"%ls%ls", e->is_dir ? L"[DIR] " : L"", e->name);
        if (e->is_dir) szs[0] = L'\0';
        else fmt_size_w(e->size, szs, 32);
        fmt_mtime_w(e->mtime, dts, 32);

        LVITEMW lvi;
        memset(&lvi, 0, sizeof(lvi));
        lvi.mask = LVIF_TEXT | LVIF_PARAM;
        lvi.iItem = row;
        lvi.lParam = i;
        lvi.pszText = label;
        ListView_InsertItem(g_cmd.l_list, &lvi);
        ListView_SetItemText(g_cmd.l_list, row, 1, szs);
        ListView_SetItemText(g_cmd.l_list, row, 2, dts);
        row++;
    }
}

static void cmd_render_remote(void) {
    if (g_cmd.r_count > 1 && g_cmd.r_items) {
        g_sort_col = g_cmd.r_sort_col;
        g_sort_desc = g_cmd.r_sort_desc;
        qsort(g_cmd.r_items, (size_t)g_cmd.r_count, sizeof(cmd_entry_t), cmp_cmd_entry);
    }
    cmd_update_sort_headers(g_cmd.r_list, g_cmd.r_sort_col, g_cmd.r_sort_desc);
    ListView_DeleteAllItems(g_cmd.r_list);
    int row = 0;
    if (strcmp(g_cmd.remote_cwd, "/media/RETROFW") != 0 && strcmp(g_cmd.remote_cwd, "/home/retrofw") != 0 &&
        strcmp(g_cmd.remote_cwd, "/") != 0) {
        LVITEMW lvi;
        memset(&lvi, 0, sizeof(lvi));
        lvi.mask = LVIF_TEXT | LVIF_PARAM;
        lvi.iItem = row;
        lvi.lParam = -1;
        lvi.pszText = L".. (Up)";
        ListView_InsertItem(g_cmd.r_list, &lvi);
        ListView_SetItemText(g_cmd.r_list, row, 2, L"");
        row++;
    }
    for (int i = 0; i < g_cmd.r_count; i++) {
        cmd_entry_t *e = &g_cmd.r_items[i];
        wchar_t label[280], szs[32], dts[32];
        swprintf(label, 280, L"%ls%ls", e->is_dir ? L"[DIR] " : L"", e->name);
        if (e->is_dir) szs[0] = L'\0';
        else fmt_size_w(e->size, szs, 32);
        fmt_mtime_w(e->mtime, dts, 32);

        LVITEMW lvi;
        memset(&lvi, 0, sizeof(lvi));
        lvi.mask = LVIF_TEXT | LVIF_PARAM;
        lvi.iItem = row;
        lvi.lParam = i;
        lvi.pszText = label;
        ListView_InsertItem(g_cmd.r_list, &lvi);
        ListView_SetItemText(g_cmd.r_list, row, 1, szs);
        ListView_SetItemText(g_cmd.r_list, row, 2, dts);
        row++;
    }
}

static void cmd_load_local_drives(void) {
    g_cmd.local_drives_mode = TRUE;
    free(g_cmd.l_items);
    g_cmd.l_items = NULL;
    g_cmd.l_count = 0;

    DWORD mask = GetLogicalDrives();
    cmd_entry_t *arr = (cmd_entry_t *)calloc(32, sizeof(cmd_entry_t));
    int cnt = 0;
    for (int i = 0; i < 26; i++) {
        if (mask & (1U << i)) {
            swprintf(arr[cnt].name, 260, L"%c:\\", L'A' + i);
            arr[cnt].is_dir = TRUE;
            cnt++;
        }
    }
    g_cmd.l_items = arr;
    g_cmd.l_count = cnt;

    SetWindowTextW(g_cmd.l_path, L"This PC (Drives)");
    ListView_DeleteAllItems(g_cmd.l_list);
    for (int i = 0; i < cnt; i++) {
        LVITEMW lvi;
        memset(&lvi, 0, sizeof(lvi));
        lvi.mask = LVIF_TEXT | LVIF_PARAM;
        lvi.iItem = i;
        lvi.lParam = i;
        lvi.pszText = arr[i].name;
        ListView_InsertItem(g_cmd.l_list, &lvi);
        ListView_SetItemText(g_cmd.l_list, i, 1, L"");
        ListView_SetItemText(g_cmd.l_list, i, 2, L"Drive");
    }
}

static void cmd_load_local(const wchar_t *dir) {
    if (!dir || !dir[0]) { cmd_load_local_drives(); return; }
    wchar_t clean[MAX_PATH];
    wcsncpy(clean, dir, MAX_PATH - 1);
    clean[MAX_PATH - 1] = L'\0';
    size_t len = wcslen(clean);
    while (len > 3 && (clean[len - 1] == L'\\' || clean[len - 1] == L'/')) clean[--len] = L'\0';

    wchar_t pat[MAX_PATH + 8];
    if (len > 0 && clean[len - 1] == L'\\') swprintf(pat, MAX_PATH + 8, L"%ls*", clean);
    else swprintf(pat, MAX_PATH + 8, L"%ls\\*", clean);

    WIN32_FIND_DATAW fd;
    HANDLE hf = FindFirstFileW(pat, &fd);
    if (hf == INVALID_HANDLE_VALUE) {
        cmd_set_status(L"Cannot open local folder.");
        return;
    }

    int cap = 128, cnt = 0;
    cmd_entry_t *arr = (cmd_entry_t *)malloc((size_t)cap * sizeof(cmd_entry_t));
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        if (cnt >= cap) {
            cap *= 2;
            arr = (cmd_entry_t *)realloc(arr, (size_t)cap * sizeof(cmd_entry_t));
        }
        wcsncpy(arr[cnt].name, fd.cFileName, 259);
        arr[cnt].name[259] = L'\0';
        arr[cnt].is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        arr[cnt].size = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        arr[cnt].mtime = filetime_to_unix(fd.ftLastWriteTime);
        cnt++;
    } while (FindNextFileW(hf, &fd));
    FindClose(hf);

    free(g_cmd.l_items);
    g_cmd.l_items = arr;
    g_cmd.l_count = cnt;
    g_cmd.local_drives_mode = FALSE;
    wcsncpy(g_cmd.local_cwd, clean, MAX_PATH - 1);
    g_cmd.local_cwd[MAX_PATH - 1] = L'\0';
    SetWindowTextW(g_cmd.l_path, g_cmd.local_cwd);
    cmd_render_local();
}

static void cmd_local_up(void) {
    if (g_cmd.local_drives_mode) return;
    wchar_t tmp[MAX_PATH];
    wcsncpy(tmp, g_cmd.local_cwd, MAX_PATH - 1);
    tmp[MAX_PATH - 1] = L'\0';
    size_t len = wcslen(tmp);
    if (len <= 3) { cmd_load_local_drives(); return; }
    wchar_t *sl = wcsrchr(tmp, L'\\');
    if (!sl) { cmd_load_local_drives(); return; }
    if (sl - tmp <= 2) { tmp[3] = L'\0'; }
    else *sl = L'\0';
    cmd_load_local(tmp);
}

/* Parse /api/ls JSON entries array into cmd_entry_t[] */
static int parse_remote_ls_json(const char *json, cmd_entry_t **out_arr) {
    *out_arr = NULL;
    const char *p = strstr(json, "\"entries\":[");
    if (!p) return 0;
    p += 11;
    int cap = 64, cnt = 0;
    cmd_entry_t *arr = (cmd_entry_t *)malloc((size_t)cap * sizeof(cmd_entry_t));
    while (*p && *p != ']') {
        const char *obj = strchr(p, '{');
        if (!obj) break;
        const char *end = strchr(obj, '}');
        if (!end) break;
        char seg[512];
        size_t slen = (size_t)(end - obj + 1);
        if (slen >= sizeof(seg)) slen = sizeof(seg) - 1;
        memcpy(seg, obj, slen);
        seg[slen] = '\0';

        char name8[260];
        json_get_str(seg, "name", name8, sizeof(name8));
        if (name8[0] && strcmp(name8, ".") != 0 && strcmp(name8, "..") != 0) {
            if (cnt >= cap) {
                cap *= 2;
                arr = (cmd_entry_t *)realloc(arr, (size_t)cap * sizeof(cmd_entry_t));
            }
            MultiByteToWideChar(CP_UTF8, 0, name8, -1, arr[cnt].name, 260);
            arr[cnt].is_dir = json_get_bool(seg, "dir", FALSE);
            arr[cnt].size   = json_get_u64(seg, "size", 0);
            arr[cnt].mtime  = json_get_u64(seg, "mtime", 0);
            cnt++;
        }
        p = end + 1;
    }
    *out_arr = arr;
    return cnt;
}

static void cmd_load_remote(const char *rdir) {
    char enc[768], url[900];
    win_url_encode(rdir, enc, sizeof(enc));
    snprintf(url, sizeof(url), "/api/ls?path=%s", enc);

    char *body = NULL;
    size_t blen = 0;
    int code = win_http_request("GET", url, &body, &blen, 4000);
    if (code != 200 || !body) {
        free(body);
        cmd_set_status(L"Cannot list handheld folder (check USB connection).");
        return;
    }

    char actual[512];
    json_get_str(body, "path", actual, sizeof(actual));
    if (actual[0]) strncpy(g_cmd.remote_cwd, actual, sizeof(g_cmd.remote_cwd) - 1);
    else strncpy(g_cmd.remote_cwd, rdir, sizeof(g_cmd.remote_cwd) - 1);
    g_cmd.remote_cwd[sizeof(g_cmd.remote_cwd) - 1] = '\0';

    cmd_entry_t *arr = NULL;
    int cnt = parse_remote_ls_json(body, &arr);
    free(body);

    free(g_cmd.r_items);
    g_cmd.r_items = arr;
    g_cmd.r_count = cnt;

    wchar_t wpath[512];
    MultiByteToWideChar(CP_UTF8, 0, g_cmd.remote_cwd, -1, wpath, 512);
    SetWindowTextW(g_cmd.r_path, wpath);
    cmd_render_remote();
}

static void cmd_remote_up(void) {
    char tmp[512];
    strncpy(tmp, g_cmd.remote_cwd, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';
    char *sl = strrchr(tmp, '/');
    if (!sl || sl == tmp) return;
    *sl = '\0';
    if (strncmp(tmp, "/media", 6) != 0 && strncmp(tmp, "/home/retrofw", 13) != 0) return;
    cmd_load_remote(tmp);
}

/* ----- Background Recursive Transfer Worker ----- */
typedef struct {
    int is_upload; /* 1 = PC -> RS-97, 0 = RS-97 -> PC */
    wchar_t local_dir[MAX_PATH];
    char remote_dir[512];
    cmd_entry_t *items;
    int count;
    wchar_t (*ext_paths)[MAX_PATH];
    int ext_count;
} xfer_job_t;

static void xfer_prog_cb(uint64_t done, uint64_t total, void *ctx) {
    (void)ctx;
    int pct = (total > 0) ? (int)((done * 100ULL) / total) : 50;
    if (pct > 100) pct = 100;
    if (g_cmd.hwnd) PostMessageW(g_cmd.hwnd, WM_CMD_XFER_PROG, (WPARAM)pct, 0);
}

static int upload_recursive(const wchar_t *lpath, const char *rpath, int *files_done) {
    if (InterlockedCompareExchange(&g_cmd.xfer_cancel, 0, 0)) return -2;
    DWORD attr = GetFileAttributesW(lpath);
    if (attr == INVALID_FILE_ATTRIBUTES) return -1;
    if (attr & FILE_ATTRIBUTE_DIRECTORY) {
        char enc[768], url[900];
        win_url_encode(rpath, enc, sizeof(enc));
        snprintf(url, sizeof(url), "/api/mkdir?path=%s", enc);
        (void)win_http_request("POST", url, NULL, NULL, 3000);

        wchar_t pat[MAX_PATH + 8];
        swprintf(pat, MAX_PATH + 8, L"%ls\\*", lpath);
        WIN32_FIND_DATAW fd;
        HANDLE hf = FindFirstFileW(pat, &fd);
        if (hf == INVALID_HANDLE_VALUE) return 0;
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            wchar_t sub_l[MAX_PATH];
            char name8[260], sub_r[640];
            swprintf(sub_l, MAX_PATH, L"%ls\\%ls", lpath, fd.cFileName);
            WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, name8, sizeof(name8), NULL, NULL);
            snprintf(sub_r, sizeof(sub_r), "%s/%s", rpath, name8);
            int rc = upload_recursive(sub_l, sub_r, files_done);
            if (rc < 0) { FindClose(hf); return rc; }
        } while (FindNextFileW(hf, &fd));
        FindClose(hf);
        return 0;
    } else {
        int rc = win_http_upload_file(lpath, rpath, xfer_prog_cb, NULL, &g_cmd.xfer_cancel);
        if (rc == 0) (*files_done)++;
        return rc;
    }
}

static int download_recursive(const char *rpath, BOOL is_dir, const wchar_t *lpath, int *files_done) {
    if (InterlockedCompareExchange(&g_cmd.xfer_cancel, 0, 0)) return -2;
    if (is_dir) {
        CreateDirectoryW(lpath, NULL);
        char enc[768], url[900];
        win_url_encode(rpath, enc, sizeof(enc));
        snprintf(url, sizeof(url), "/api/ls?path=%s", enc);
        char *body = NULL;
        if (win_http_request("GET", url, &body, NULL, 4000) != 200 || !body) { free(body); return -1; }
        cmd_entry_t *arr = NULL;
        int cnt = parse_remote_ls_json(body, &arr);
        free(body);
        for (int i = 0; i < cnt; i++) {
            char name8[260], sub_r[640];
            wchar_t sub_l[MAX_PATH];
            WideCharToMultiByte(CP_UTF8, 0, arr[i].name, -1, name8, sizeof(name8), NULL, NULL);
            snprintf(sub_r, sizeof(sub_r), "%s/%s", rpath, name8);
            swprintf(sub_l, MAX_PATH, L"%ls\\%ls", lpath, arr[i].name);
            int rc = download_recursive(sub_r, arr[i].is_dir, sub_l, files_done);
            if (rc < 0) { free(arr); return rc; }
        }
        free(arr);
        return 0;
    } else {
        char enc[768], url[900];
        win_url_encode(rpath, enc, sizeof(enc));
        snprintf(url, sizeof(url), "/api/file?path=%s", enc);
        int rc = win_http_download_file(url, lpath, xfer_prog_cb, NULL, &g_cmd.xfer_cancel);
        if (rc == 0) (*files_done)++;
        return rc;
    }
}

static DWORD WINAPI cmd_xfer_thread_proc(LPVOID arg) {
    xfer_job_t *job = (xfer_job_t *)arg;
    int files_done = 0, rc = 0;
    if (job->ext_paths && job->ext_count > 0) {
        for (int i = 0; i < job->ext_count; i++) {
            const wchar_t *lp = job->ext_paths[i];
            const wchar_t *base = wcsrchr(lp, L'\\');
            if (!base) base = wcsrchr(lp, L'/');
            base = base ? (base + 1) : lp;
            if (!base[0]) continue;
            char name8[260], rpath[640];
            WideCharToMultiByte(CP_UTF8, 0, base, -1, name8, sizeof(name8), NULL, NULL);
            snprintf(rpath, sizeof(rpath), "%s/%s", job->remote_dir, name8);
            rc = upload_recursive(lp, rpath, &files_done);
            if (rc < 0) break;
        }
    } else {
        for (int i = 0; i < job->count; i++) {
            char name8[260], rpath[640];
            wchar_t lpath[MAX_PATH];
            WideCharToMultiByte(CP_UTF8, 0, job->items[i].name, -1, name8, sizeof(name8), NULL, NULL);
            snprintf(rpath, sizeof(rpath), "%s/%s", job->remote_dir, name8);
            size_t llen = wcslen(job->local_dir);
            if (llen > 0 && job->local_dir[llen - 1] == L'\\')
                swprintf(lpath, MAX_PATH, L"%ls%ls", job->local_dir, job->items[i].name);
            else
                swprintf(lpath, MAX_PATH, L"%ls\\%ls", job->local_dir, job->items[i].name);

            if (job->is_upload) rc = upload_recursive(lpath, rpath, &files_done);
            else rc = download_recursive(rpath, job->items[i].is_dir, lpath, &files_done);
            if (rc < 0) break;
        }
    }
    if (rc == -2) snprintf(g_cmd.xfer_status, sizeof(g_cmd.xfer_status), "Transfer cancelled (%d file(s) completed).", files_done);
    else if (rc < 0) snprintf(g_cmd.xfer_status, sizeof(g_cmd.xfer_status), "Transfer failed after %d file(s).", files_done);
    else snprintf(g_cmd.xfer_status, sizeof(g_cmd.xfer_status), "%s complete: %d file(s).",
                  job->is_upload ? "Upload to RS-97" : "Download to PC", files_done);

    free(job->items);
    free(job->ext_paths);
    free(job);
    if (g_cmd.hwnd) PostMessageW(g_cmd.hwnd, WM_CMD_XFER_DONE, (WPARAM)(rc == 0), 0);
    return 0;
}

static void cmd_start_external_upload(wchar_t (*paths)[MAX_PATH], int count) {
    if (g_cmd.xfer_busy || !paths || count <= 0) { free(paths); return; }
    xfer_job_t *job = (xfer_job_t *)calloc(1, sizeof(xfer_job_t));
    job->is_upload = 1;
    strncpy(job->remote_dir, g_cmd.remote_cwd, sizeof(job->remote_dir) - 1);
    job->ext_paths = paths;
    job->ext_count = count;

    g_cmd.xfer_busy = TRUE;
    InterlockedExchange(&g_cmd.xfer_cancel, 0);
    EnableWindow(g_cmd.btn_push, FALSE);
    EnableWindow(g_cmd.btn_pull, FALSE);
    EnableWindow(g_cmd.btn_del, FALSE);
    EnableWindow(g_cmd.btn_cancel, TRUE);
    SendMessageW(g_cmd.pbar, PBM_SETPOS, 0, 0);
    cmd_set_status(L"Uploading dropped item(s) to RS-97 Plus...");
    g_cmd.xfer_thread = CreateThread(NULL, 0, cmd_xfer_thread_proc, job, 0, NULL);
}

static void cmd_start_transfer(int is_upload) {
    if (g_cmd.xfer_busy) return;
    if (g_cmd.local_drives_mode) { cmd_set_status(L"Open a local folder (not Drives list) first."); return; }

    HWND lv = is_upload ? g_cmd.l_list : g_cmd.r_list;
    cmd_entry_t *src = is_upload ? g_cmd.l_items : g_cmd.r_items;
    int src_cnt = is_upload ? g_cmd.l_count : g_cmd.r_count;

    int sel_cnt = ListView_GetSelectedCount(lv);
    if (sel_cnt <= 0) {
        cmd_set_status(is_upload ? L"Select file(s) or folder(s) in the Computer (left) pane first."
                                 : L"Select file(s) or folder(s) in the RS-97 Plus (right) pane first.");
        return;
    }
    cmd_entry_t *picked = (cmd_entry_t *)malloc((size_t)sel_cnt * sizeof(cmd_entry_t));
    int n = 0, idx = -1;
    while ((idx = ListView_GetNextItem(lv, idx, LVNI_SELECTED)) != -1) {
        LVITEMW lvi;
        memset(&lvi, 0, sizeof(lvi));
        lvi.mask = LVIF_PARAM;
        lvi.iItem = idx;
        if (ListView_GetItem(lv, &lvi) && lvi.lParam >= 0 && lvi.lParam < src_cnt) {
            picked[n++] = src[lvi.lParam];
        }
    }
    if (n == 0) { free(picked); return; }

    xfer_job_t *job = (xfer_job_t *)calloc(1, sizeof(xfer_job_t));
    job->is_upload = is_upload;
    wcsncpy(job->local_dir, g_cmd.local_cwd, MAX_PATH - 1);
    strncpy(job->remote_dir, g_cmd.remote_cwd, sizeof(job->remote_dir) - 1);
    job->items = picked;
    job->count = n;

    g_cmd.xfer_busy = TRUE;
    InterlockedExchange(&g_cmd.xfer_cancel, 0);
    EnableWindow(g_cmd.btn_push, FALSE);
    EnableWindow(g_cmd.btn_pull, FALSE);
    EnableWindow(g_cmd.btn_del, FALSE);
    EnableWindow(g_cmd.btn_cancel, TRUE);
    SendMessageW(g_cmd.pbar, PBM_SETPOS, 0, 0);
    cmd_set_status(is_upload ? L"Uploading to RS-97 Plus..." : L"Downloading from RS-97 Plus...");
    g_cmd.xfer_thread = CreateThread(NULL, 0, cmd_xfer_thread_proc, job, 0, NULL);
}

/* Simple inline input dialog for New Folder */
typedef struct {
    const wchar_t *title;
    wchar_t out[128];
    BOOL ok;
} input_dlg_t;

static LRESULT CALLBACK input_dlg_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    input_dlg_t *d = (input_dlg_t *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    switch (msg) {
    case WM_CREATE: {
        CREATESTRUCTW *cs = (CREATESTRUCTW *)lp;
        d = (input_dlg_t *)cs->lpCreateParams;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)d);
        apply_dark_titlebar(hwnd);
        HWND lbl = CreateWindowW(L"STATIC", L"Folder name:", WS_CHILD | WS_VISIBLE, 14, 14, 280, 20, hwnd, NULL, g_hInst, NULL);
        HWND ed  = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 14, 38, 280, 26, hwnd, (HMENU)101, g_hInst, NULL);
        HWND b1  = CreateWindowW(L"BUTTON", L"Create", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 134, 76, 76, 28, hwnd, (HMENU)IDOK, g_hInst, NULL);
        HWND b2  = CreateWindowW(L"BUTTON", L"Cancel", WS_CHILD | WS_VISIBLE, 218, 76, 76, 28, hwnd, (HMENU)IDCANCEL, g_hInst, NULL);
        SendMessageW(lbl, WM_SETFONT, (WPARAM)g_fontUI, TRUE);
        SendMessageW(ed,  WM_SETFONT, (WPARAM)g_fontUI, TRUE);
        SendMessageW(b1,  WM_SETFONT, (WPARAM)g_fontUI, TRUE);
        SendMessageW(b2,  WM_SETFONT, (WPARAM)g_fontUI, TRUE);
        SetFocus(ed);
        return 0;
    }
    case WM_CTLCOLORSTATIC:
        SetTextColor((HDC)wp, RGB(226, 232, 240));
        SetBkColor((HDC)wp, RGB(15, 23, 42));
        return (LRESULT)g_brBg;
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK && d) {
            GetDlgItemTextW(hwnd, 101, d->out, 127);
            d->ok = (d->out[0] != L'\0');
            DestroyWindow(hwnd);
            return 0;
        }
        if (LOWORD(wp) == IDCANCEL) { DestroyWindow(hwnd); return 0; }
        break;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static BOOL prompt_folder_name(HWND parent, const wchar_t *title, wchar_t *out, size_t out_sz) {
    static BOOL reg = FALSE;
    if (!reg) {
        WNDCLASSW wc;
        memset(&wc, 0, sizeof(wc));
        wc.lpfnWndProc = input_dlg_proc;
        wc.hInstance = g_hInst;
        wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
        wc.hbrBackground = g_brBg;
        wc.lpszClassName = L"RS97InputDlg";
        RegisterClassW(&wc);
        reg = TRUE;
    }
    input_dlg_t d;
    memset(&d, 0, sizeof(d));
    d.title = title;
    RECT pr;
    GetWindowRect(parent, &pr);
    HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, L"RS97InputDlg", title,
        WS_CAPTION | WS_SYSMENU | WS_VISIBLE | WS_POPUP,
        pr.left + (pr.right - pr.left - 320) / 2, pr.top + (pr.bottom - pr.top - 150) / 2,
        320, 150, parent, NULL, g_hInst, &d);
    EnableWindow(parent, FALSE);
    MSG m;
    while (IsWindow(dlg) && GetMessageW(&m, NULL, 0, 0)) {
        if (!IsDialogMessageW(dlg, &m)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
    EnableWindow(parent, TRUE);
    SetForegroundWindow(parent);
    if (d.ok) {
        wcsncpy(out, d.out, out_sz - 1);
        out[out_sz - 1] = L'\0';
        return TRUE;
    }
    return FALSE;
}

static void cmd_mkdir_active(void) {
    wchar_t name[128];
    if (!prompt_folder_name(g_cmd.hwnd,
            g_cmd.active_side == 0 ? L"New Folder (Computer)" : L"New Folder (RS-97 Plus)",
            name, 128))
        return;
    if (g_cmd.active_side == 0) {
        if (g_cmd.local_drives_mode) return;
        wchar_t full[MAX_PATH];
        swprintf(full, MAX_PATH, L"%ls\\%ls", g_cmd.local_cwd, name);
        CreateDirectoryW(full, NULL);
        cmd_load_local(g_cmd.local_cwd);
    } else {
        char name8[260], rpath[640], enc[768], url[900];
        WideCharToMultiByte(CP_UTF8, 0, name, -1, name8, sizeof(name8), NULL, NULL);
        snprintf(rpath, sizeof(rpath), "%s/%s", g_cmd.remote_cwd, name8);
        win_url_encode(rpath, enc, sizeof(enc));
        snprintf(url, sizeof(url), "/api/mkdir?path=%s", enc);
        if (win_http_request("POST", url, NULL, NULL, 3000) == 200) {
            cmd_load_remote(g_cmd.remote_cwd);
            cmd_set_status(L"Created folder on RS-97 Plus.");
        } else {
            cmd_set_status(L"Failed to create folder on RS-97 Plus.");
        }
    }
}

static void cmd_delete_active(void) {
    HWND lv = (g_cmd.active_side == 0) ? g_cmd.l_list : g_cmd.r_list;
    cmd_entry_t *src = (g_cmd.active_side == 0) ? g_cmd.l_items : g_cmd.r_items;
    int src_cnt = (g_cmd.active_side == 0) ? g_cmd.l_count : g_cmd.r_count;
    int sel = ListView_GetSelectedCount(lv);
    if (sel <= 0) return;

    wchar_t q[160];
    swprintf(q, 160, L"Permanently delete %d selected item(s) on %ls?",
             sel, g_cmd.active_side == 0 ? L"Computer" : L"RS-97 Plus");
    if (MessageBoxW(g_cmd.hwnd, q, L"Confirm Delete", MB_YESNO | MB_ICONWARNING) != IDYES) return;

    int idx = -1;
    while ((idx = ListView_GetNextItem(lv, idx, LVNI_SELECTED)) != -1) {
        LVITEMW lvi;
        memset(&lvi, 0, sizeof(lvi));
        lvi.mask = LVIF_PARAM;
        lvi.iItem = idx;
        if (!ListView_GetItem(lv, &lvi) || lvi.lParam < 0 || lvi.lParam >= src_cnt) continue;
        cmd_entry_t *e = &src[lvi.lParam];
        if (g_cmd.active_side == 0) {
            wchar_t full[MAX_PATH];
            swprintf(full, MAX_PATH, L"%ls\\%ls", g_cmd.local_cwd, e->name);
            if (e->is_dir) RemoveDirectoryW(full);
            else DeleteFileW(full);
        } else {
            char name8[260], rpath[640], enc[768], url[900];
            WideCharToMultiByte(CP_UTF8, 0, e->name, -1, name8, sizeof(name8), NULL, NULL);
            snprintf(rpath, sizeof(rpath), "%s/%s", g_cmd.remote_cwd, name8);
            win_url_encode(rpath, enc, sizeof(enc));
            snprintf(url, sizeof(url), "/api/rm?path=%s", enc);
            (void)win_http_request("POST", url, NULL, NULL, 3000);
        }
    }
    if (g_cmd.active_side == 0) cmd_load_local(g_cmd.local_cwd);
    else cmd_load_remote(g_cmd.remote_cwd);
    cmd_set_status(L"Deleted selected item(s).");
}

static void cmd_layout(HWND hwnd) {
    RECT rc;
    GetClientRect(hwnd, &rc);
    int W = rc.right - rc.left;
    int H = rc.bottom - rc.top;
    if (W < 400 || H < 300) return;

    int pad = 10, gap = 10;
    int half = (W - pad * 2 - gap) / 2;
    int rx = pad + half + gap;
    int listY = 74;
    int botH = 74;
    int listH = H - listY - botH - pad;
    if (listH < 100) listH = 100;

    int nameW = half - 216;
    if (nameW < 120) nameW = 120;
    MoveWindow(g_cmd.l_path, pad, 42, half, 24, TRUE);
    MoveWindow(g_cmd.l_list, pad, listY, half, listH, TRUE);
    ListView_SetColumnWidth(g_cmd.l_list, 0, nameW);

    MoveWindow(g_cmd.r_path, rx, 42, half, 24, TRUE);
    MoveWindow(g_cmd.r_list, rx, listY, half, listH, TRUE);
    ListView_SetColumnWidth(g_cmd.r_list, 0, nameW);

    int bx = rx;
    MoveWindow(GetDlgItem(hwnd, IDC_CMD_R_SD),   bx,       10, 68, 26, TRUE);
    MoveWindow(GetDlgItem(hwnd, IDC_CMD_R_ROMS), bx + 72,  10, 56, 26, TRUE);
    MoveWindow(GetDlgItem(hwnd, IDC_CMD_R_APPS), bx + 132, 10, 52, 26, TRUE);
    MoveWindow(GetDlgItem(hwnd, IDC_CMD_R_HOME), bx + 188, 10, 54, 26, TRUE);
    MoveWindow(GetDlgItem(hwnd, IDC_CMD_R_UP),   bx + 246, 10, 44, 26, TRUE);

    int by = listY + listH + 8;
    MoveWindow(g_cmd.btn_push,    pad,       by, 130, 30, TRUE);
    MoveWindow(g_cmd.btn_pull,    pad + 136, by, 120, 30, TRUE);
    MoveWindow(g_cmd.btn_mkdir,   pad + 262, by, 108, 30, TRUE);
    MoveWindow(g_cmd.btn_del,     pad + 376, by,  86, 30, TRUE);
    MoveWindow(g_cmd.btn_refresh, pad + 468, by,  78, 30, TRUE);
    MoveWindow(g_cmd.btn_backup,  pad + 552, by, 140, 30, TRUE);
    MoveWindow(g_cmd.btn_cancel,  W - pad - 82, by, 82, 30, TRUE);

    int sy = by + 38;
    MoveWindow(g_cmd.pbar,   pad, sy, 220, 18, TRUE);
    MoveWindow(g_cmd.status, pad + 230, sy, W - pad * 2 - 230, 20, TRUE);
}

static HWND make_cmd_listview(HWND parent, int id) {
    HWND lv = CreateWindowExW(WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
        WS_CHILD | WS_VISIBLE | LVS_REPORT | LVS_SHOWSELALWAYS,
        0, 0, 100, 100, parent, (HMENU)(intptr_t)id, g_hInst, NULL);
    ListView_SetExtendedListViewStyle(lv, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    ListView_SetBkColor(lv, RGB(15, 23, 42));
    ListView_SetTextBkColor(lv, RGB(15, 23, 42));
    ListView_SetTextColor(lv, RGB(241, 245, 249));
    SendMessageW(lv, WM_SETFONT, (WPARAM)g_fontUI, TRUE);

    LVCOLUMNW col;
    memset(&col, 0, sizeof(col));
    col.mask = LVCF_TEXT | LVCF_WIDTH;
    col.pszText = L"Name \x25B2"; col.cx = 230; ListView_InsertColumn(lv, 0, &col);
    col.pszText = L"Size";        col.cx = 78;  ListView_InsertColumn(lv, 1, &col);
    col.pszText = L"Modified";    col.cx = 116; ListView_InsertColumn(lv, 2, &col);
    return lv;
}

static LRESULT CALLBACK commander_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        apply_dark_titlebar(hwnd);
        DragAcceptFiles(hwnd, TRUE);
        int x = 10;
        HWND b;
        b = CreateWindowW(L"BUTTON", L"Home",      WS_CHILD | WS_VISIBLE, x,       10, 58, 26, hwnd, (HMENU)IDC_CMD_L_HOME,   g_hInst, NULL); SendMessageW(b, WM_SETFONT, (WPARAM)g_fontUI, TRUE);
        b = CreateWindowW(L"BUTTON", L"Downloads", WS_CHILD | WS_VISIBLE, x + 62,  10, 82, 26, hwnd, (HMENU)IDC_CMD_L_DL,     g_hInst, NULL); SendMessageW(b, WM_SETFONT, (WPARAM)g_fontUI, TRUE);
        b = CreateWindowW(L"BUTTON", L"Desktop",   WS_CHILD | WS_VISIBLE, x + 148, 10, 68, 26, hwnd, (HMENU)IDC_CMD_L_DESK,   g_hInst, NULL); SendMessageW(b, WM_SETFONT, (WPARAM)g_fontUI, TRUE);
        b = CreateWindowW(L"BUTTON", L"Drives",    WS_CHILD | WS_VISIBLE, x + 220, 10, 56, 26, hwnd, (HMENU)IDC_CMD_L_DRIVES, g_hInst, NULL); SendMessageW(b, WM_SETFONT, (WPARAM)g_fontUI, TRUE);
        b = CreateWindowW(L"BUTTON", L"Up",        WS_CHILD | WS_VISIBLE, x + 280, 10, 44, 26, hwnd, (HMENU)IDC_CMD_L_UP,     g_hInst, NULL); SendMessageW(b, WM_SETFONT, (WPARAM)g_fontUI, TRUE);

        b = CreateWindowW(L"BUTTON", L"SD Root",   WS_CHILD | WS_VISIBLE, 500, 10, 68, 26, hwnd, (HMENU)IDC_CMD_R_SD,   g_hInst, NULL); SendMessageW(b, WM_SETFONT, (WPARAM)g_fontUI, TRUE);
        b = CreateWindowW(L"BUTTON", L"ROMs",      WS_CHILD | WS_VISIBLE, 572, 10, 56, 26, hwnd, (HMENU)IDC_CMD_R_ROMS, g_hInst, NULL); SendMessageW(b, WM_SETFONT, (WPARAM)g_fontUI, TRUE);
        b = CreateWindowW(L"BUTTON", L"Apps",      WS_CHILD | WS_VISIBLE, 632, 10, 52, 26, hwnd, (HMENU)IDC_CMD_R_APPS, g_hInst, NULL); SendMessageW(b, WM_SETFONT, (WPARAM)g_fontUI, TRUE);
        b = CreateWindowW(L"BUTTON", L"Home",      WS_CHILD | WS_VISIBLE, 688, 10, 54, 26, hwnd, (HMENU)IDC_CMD_R_HOME, g_hInst, NULL); SendMessageW(b, WM_SETFONT, (WPARAM)g_fontUI, TRUE);
        b = CreateWindowW(L"BUTTON", L"Up",        WS_CHILD | WS_VISIBLE, 746, 10, 44, 26, hwnd, (HMENU)IDC_CMD_R_UP,   g_hInst, NULL); SendMessageW(b, WM_SETFONT, (WPARAM)g_fontUI, TRUE);

        g_cmd.l_path = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_READONLY, 0, 0, 100, 24, hwnd, (HMENU)IDC_CMD_L_PATH, g_hInst, NULL);
        g_cmd.r_path = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_READONLY, 0, 0, 100, 24, hwnd, (HMENU)IDC_CMD_R_PATH, g_hInst, NULL);
        SendMessageW(g_cmd.l_path, WM_SETFONT, (WPARAM)g_fontUI, TRUE);
        SendMessageW(g_cmd.r_path, WM_SETFONT, (WPARAM)g_fontUI, TRUE);

        g_cmd.l_list = make_cmd_listview(hwnd, IDC_CMD_L_LIST);
        g_cmd.r_list = make_cmd_listview(hwnd, IDC_CMD_R_LIST);

        g_cmd.btn_push    = CreateWindowW(L"BUTTON", L"Copy -> RS-97 (F5)", WS_CHILD | WS_VISIBLE, 0, 0, 120, 30, hwnd, (HMENU)IDC_CMD_PUSH,    g_hInst, NULL);
        g_cmd.btn_pull    = CreateWindowW(L"BUTTON", L"<- Copy to PC",      WS_CHILD | WS_VISIBLE, 0, 0, 120, 30, hwnd, (HMENU)IDC_CMD_PULL,    g_hInst, NULL);
        g_cmd.btn_mkdir   = CreateWindowW(L"BUTTON", L"+ New Folder (F7)",  WS_CHILD | WS_VISIBLE, 0, 0, 108, 30, hwnd, (HMENU)IDC_CMD_MKDIR,   g_hInst, NULL);
        g_cmd.btn_del     = CreateWindowW(L"BUTTON", L"Delete (Del)",       WS_CHILD | WS_VISIBLE, 0, 0,  86, 30, hwnd, (HMENU)IDC_CMD_DEL,     g_hInst, NULL);
        g_cmd.btn_refresh = CreateWindowW(L"BUTTON", L"Refresh",            WS_CHILD | WS_VISIBLE, 0, 0,  78, 30, hwnd, (HMENU)IDC_CMD_REFRESH, g_hInst, NULL);
        g_cmd.btn_backup  = CreateWindowW(L"BUTTON", L"Backup Saves (.tgz)",WS_CHILD | WS_VISIBLE, 0, 0, 140, 30, hwnd, (HMENU)IDC_CMD_BACKUP,  g_hInst, NULL);
        g_cmd.btn_cancel  = CreateWindowW(L"BUTTON", L"Cancel",             WS_CHILD | WS_VISIBLE | WS_DISABLED, 0, 0, 82, 30, hwnd, (HMENU)IDC_CMD_CANCEL, g_hInst, NULL);
        g_cmd.pbar        = CreateWindowExW(0, PROGRESS_CLASSW, NULL, WS_CHILD | WS_VISIBLE, 0, 0, 220, 18, hwnd, (HMENU)IDC_CMD_PBAR, g_hInst, NULL);
        g_cmd.status      = CreateWindowW(L"STATIC", L"Drag & drop between panes or from Explorer | Click Name/Size/Modified to sort | Double-click to open",
                                          WS_CHILD | WS_VISIBLE, 0, 0, 400, 20, hwnd, (HMENU)IDC_CMD_STATUS, g_hInst, NULL);

        HWND ctrls[] = { g_cmd.btn_push, g_cmd.btn_pull, g_cmd.btn_mkdir, g_cmd.btn_del,
                         g_cmd.btn_refresh, g_cmd.btn_backup, g_cmd.btn_cancel, g_cmd.status };
        for (int i = 0; i < (int)(sizeof(ctrls)/sizeof(ctrls[0])); i++)
            SendMessageW(ctrls[i], WM_SETFONT, (WPARAM)g_fontUI, TRUE);

        SendMessageW(g_cmd.pbar, PBM_SETRANGE, 0, MAKELPARAM(0, 100));
        cmd_layout(hwnd);

        wchar_t home[MAX_PATH] = L"C:\\";
        GetEnvironmentVariableW(L"USERPROFILE", home, MAX_PATH);
        cmd_load_local(home);
        cmd_load_remote("/media/RETROFW");
        return 0;
    }
    case WM_SIZE:
        cmd_layout(hwnd);
        return 0;
    case WM_CTLCOLORSTATIC:
        SetTextColor((HDC)wp, RGB(148, 163, 184));
        SetBkColor((HDC)wp, RGB(15, 23, 42));
        return (LRESULT)g_brBg;
    case WM_NOTIFY: {
        NMHDR *nm = (NMHDR *)lp;
        if (nm->idFrom == IDC_CMD_L_LIST || nm->idFrom == IDC_CMD_R_LIST) {
            if (nm->code == NM_SETFOCUS || nm->code == NM_CLICK) {
                g_cmd.active_side = (nm->idFrom == IDC_CMD_L_LIST) ? 0 : 1;
            } else if (nm->code == NM_DBLCLK) {
                NMITEMACTIVATE *ia = (NMITEMACTIVATE *)lp;
                if (ia->iItem < 0) return 0;
                LVITEMW lvi;
                memset(&lvi, 0, sizeof(lvi));
                lvi.mask = LVIF_PARAM;
                lvi.iItem = ia->iItem;
                if (!ListView_GetItem(nm->hwndFrom, &lvi)) return 0;
                if (nm->idFrom == IDC_CMD_L_LIST) {
                    if (lvi.lParam == -1) { cmd_local_up(); }
                    else if (lvi.lParam >= 0 && lvi.lParam < g_cmd.l_count) {
                        cmd_entry_t *e = &g_cmd.l_items[lvi.lParam];
                        if (e->is_dir) {
                            if (g_cmd.local_drives_mode) cmd_load_local(e->name);
                            else {
                                wchar_t sub[MAX_PATH];
                                size_t ll = wcslen(g_cmd.local_cwd);
                                if (ll > 0 && g_cmd.local_cwd[ll - 1] == L'\\') swprintf(sub, MAX_PATH, L"%ls%ls", g_cmd.local_cwd, e->name);
                                else swprintf(sub, MAX_PATH, L"%ls\\%ls", g_cmd.local_cwd, e->name);
                                cmd_load_local(sub);
                            }
                        } else {
                            cmd_start_transfer(1);
                        }
                    }
                } else {
                    if (lvi.lParam == -1) { cmd_remote_up(); }
                    else if (lvi.lParam >= 0 && lvi.lParam < g_cmd.r_count) {
                        cmd_entry_t *e = &g_cmd.r_items[lvi.lParam];
                        if (e->is_dir) {
                            char name8[260], sub[640];
                            WideCharToMultiByte(CP_UTF8, 0, e->name, -1, name8, sizeof(name8), NULL, NULL);
                            snprintf(sub, sizeof(sub), "%s/%s", g_cmd.remote_cwd, name8);
                            cmd_load_remote(sub);
                        } else {
                            cmd_start_transfer(0);
                        }
                    }
                }
            } else if (nm->code == LVN_COLUMNCLICK) {
                NMLISTVIEW *lv = (NMLISTVIEW *)lp;
                int col = lv->iSubItem;
                if (col >= 0 && col <= 2) {
                    if (nm->idFrom == IDC_CMD_L_LIST) {
                        if (g_cmd.l_sort_col == col) g_cmd.l_sort_desc = !g_cmd.l_sort_desc;
                        else { g_cmd.l_sort_col = col; g_cmd.l_sort_desc = (col != 0); }
                        cmd_render_local();
                    } else {
                        if (g_cmd.r_sort_col == col) g_cmd.r_sort_desc = !g_cmd.r_sort_desc;
                        else { g_cmd.r_sort_col = col; g_cmd.r_sort_desc = (col != 0); }
                        cmd_render_remote();
                    }
                }
            } else if (nm->code == LVN_BEGINDRAG) {
                if (!g_cmd.xfer_busy) {
                    int from = (nm->idFrom == IDC_CMD_L_LIST) ? 0 : 1;
                    if (!(from == 0 && g_cmd.local_drives_mode)) {
                        HWND src_lv = (from == 0) ? g_cmd.l_list : g_cmd.r_list;
                        if (ListView_GetSelectedCount(src_lv) > 0) {
                            g_cmd.active_side = from;
                            g_cmd.dragging = TRUE;
                            g_cmd.drag_from = from;
                            SetCapture(hwnd);
                            cmd_set_status(from == 0
                                ? L"Dragging... Drop onto RS-97 Plus (right) pane to upload."
                                : L"Dragging... Drop onto Computer (left) pane to download.");
                        }
                    }
                }
            } else if (nm->code == LVN_KEYDOWN) {
                NMLVKEYDOWN *kd = (NMLVKEYDOWN *)lp;
                if (kd->wVKey == VK_F5) cmd_start_transfer(g_cmd.active_side == 0 ? 1 : 0);
                else if (kd->wVKey == VK_F7) cmd_mkdir_active();
                else if (kd->wVKey == VK_DELETE) cmd_delete_active();
                else if (kd->wVKey == VK_BACK) { if (g_cmd.active_side == 0) cmd_local_up(); else cmd_remote_up(); }
                else if (kd->wVKey == VK_TAB) {
                    g_cmd.active_side = 1 - g_cmd.active_side;
                    SetFocus(g_cmd.active_side == 0 ? g_cmd.l_list : g_cmd.r_list);
                }
            }
        }
        return 0;
    }
    case WM_MOUSEMOVE:
        if (g_cmd.dragging) {
            POINT pt = { (short)LOWORD(lp), (short)HIWORD(lp) };
            ClientToScreen(hwnd, &pt);
            RECT tr;
            HWND target = (g_cmd.drag_from == 0) ? g_cmd.r_list : g_cmd.l_list;
            GetWindowRect(target, &tr);
            SetCursor(LoadCursorW(NULL, PtInRect(&tr, pt) ? IDC_HAND : IDC_NO));
            return 0;
        }
        break;
    case WM_LBUTTONUP:
        if (g_cmd.dragging) {
            int from = g_cmd.drag_from;
            g_cmd.dragging = FALSE;
            ReleaseCapture();
            SetCursor(LoadCursorW(NULL, IDC_ARROW));
            POINT pt = { (short)LOWORD(lp), (short)HIWORD(lp) };
            ClientToScreen(hwnd, &pt);
            RECT tr;
            HWND target = (from == 0) ? g_cmd.r_list : g_cmd.l_list;
            GetWindowRect(target, &tr);
            if (PtInRect(&tr, pt)) {
                cmd_start_transfer(from == 0 ? 1 : 0);
            } else {
                cmd_set_status(L"Drag cancelled.");
            }
            return 0;
        }
        break;
    case WM_CAPTURECHANGED:
    case WM_CANCELMODE:
        if (g_cmd.dragging) {
            g_cmd.dragging = FALSE;
            SetCursor(LoadCursorW(NULL, IDC_ARROW));
        }
        break;
    case WM_DROPFILES: {
        HDROP hd = (HDROP)wp;
        UINT cnt = DragQueryFileW(hd, 0xFFFFFFFF, NULL, 0);
        if (cnt > 0 && !g_cmd.xfer_busy) {
            wchar_t (*paths)[MAX_PATH] = (wchar_t (*)[MAX_PATH])calloc(cnt, MAX_PATH * sizeof(wchar_t));
            int valid = 0;
            if (paths) {
                for (UINT i = 0; i < cnt; i++) {
                    if (DragQueryFileW(hd, i, paths[valid], MAX_PATH) > 0) valid++;
                }
                if (valid > 0) cmd_start_external_upload(paths, valid);
                else free(paths);
            }
        }
        DragFinish(hd);
        return 0;
    }
    case WM_CMD_XFER_PROG:
        SendMessageW(g_cmd.pbar, PBM_SETPOS, wp, 0);
        return 0;
    case WM_CMD_XFER_DONE: {
        g_cmd.xfer_busy = FALSE;
        if (g_cmd.xfer_thread) { CloseHandle(g_cmd.xfer_thread); g_cmd.xfer_thread = NULL; }
        EnableWindow(g_cmd.btn_push, TRUE);
        EnableWindow(g_cmd.btn_pull, TRUE);
        EnableWindow(g_cmd.btn_del, TRUE);
        EnableWindow(g_cmd.btn_cancel, FALSE);
        SendMessageW(g_cmd.pbar, PBM_SETPOS, wp ? 100 : 0, 0);
        wchar_t wmsg[256];
        MultiByteToWideChar(CP_UTF8, 0, g_cmd.xfer_status, -1, wmsg, 256);
        cmd_set_status(wmsg);
        if (!g_cmd.local_drives_mode) cmd_load_local(g_cmd.local_cwd);
        cmd_load_remote(g_cmd.remote_cwd);
        return 0;
    }
    case WM_COMMAND: {
        int id = LOWORD(wp);
        wchar_t home[MAX_PATH] = L"C:\\", sub[MAX_PATH];
        GetEnvironmentVariableW(L"USERPROFILE", home, MAX_PATH);
        if (id == IDC_CMD_L_HOME)   cmd_load_local(home);
        else if (id == IDC_CMD_L_DL)   { swprintf(sub, MAX_PATH, L"%ls\\Downloads", home); cmd_load_local(sub); }
        else if (id == IDC_CMD_L_DESK) { swprintf(sub, MAX_PATH, L"%ls\\Desktop", home);   cmd_load_local(sub); }
        else if (id == IDC_CMD_L_DRIVES) cmd_load_local_drives();
        else if (id == IDC_CMD_L_UP)     cmd_local_up();
        else if (id == IDC_CMD_R_SD)     cmd_load_remote("/media/RETROFW");
        else if (id == IDC_CMD_R_ROMS)   cmd_load_remote("/media/RETROFW/roms");
        else if (id == IDC_CMD_R_APPS)   cmd_load_remote("/media/RETROFW/apps");
        else if (id == IDC_CMD_R_HOME)   cmd_load_remote("/home/retrofw");
        else if (id == IDC_CMD_R_UP)     cmd_remote_up();
        else if (id == IDC_CMD_PUSH)     cmd_start_transfer(1);
        else if (id == IDC_CMD_PULL)     cmd_start_transfer(0);
        else if (id == IDC_CMD_MKDIR)    cmd_mkdir_active();
        else if (id == IDC_CMD_DEL)      cmd_delete_active();
        else if (id == IDC_CMD_REFRESH)  { if (!g_cmd.local_drives_mode) cmd_load_local(g_cmd.local_cwd); cmd_load_remote(g_cmd.remote_cwd); }
        else if (id == IDC_CMD_BACKUP)   start_backup_saves(hwnd);
        else if (id == IDC_CMD_CANCEL)   InterlockedExchange(&g_cmd.xfer_cancel, 1);
        return 0;
    }
    case WM_CLOSE:
        InterlockedExchange(&g_cmd.xfer_cancel, 1);
        if (g_cmd.xfer_thread) {
            WaitForSingleObject(g_cmd.xfer_thread, 1500);
            CloseHandle(g_cmd.xfer_thread);
            g_cmd.xfer_thread = NULL;
        }
        free(g_cmd.l_items); g_cmd.l_items = NULL; g_cmd.l_count = 0;
        free(g_cmd.r_items); g_cmd.r_items = NULL; g_cmd.r_count = 0;
        DestroyWindow(hwnd);
        g_cmd.hwnd = NULL;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void open_commander(void) {
    if (g_cmd.hwnd) {
        SetForegroundWindow(g_cmd.hwnd);
        return;
    }
    static BOOL reg = FALSE;
    if (!reg) {
        WNDCLASSW wc;
        memset(&wc, 0, sizeof(wc));
        wc.lpfnWndProc = commander_wnd_proc;
        wc.hInstance = g_hInst;
        wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
        wc.hbrBackground = g_brBg;
        wc.lpszClassName = L"RS97CommanderClass";
        RegisterClassW(&wc);
        reg = TRUE;
    }
    memset(&g_cmd, 0, sizeof(g_cmd));
    g_cmd.hwnd = CreateWindowExW(
        0, L"RS97CommanderClass",
        L"RS-97 Plus — File Commander  (Computer <-> Handheld)",
        WS_OVERLAPPEDWINDOW | WS_VISIBLE,
        CW_USEDEFAULT, CW_USEDEFAULT, 1020, 660,
        NULL, NULL, g_hInst, NULL);
}

#endif /* RS97_WIN_COMMANDER_H */
