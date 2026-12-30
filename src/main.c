#define WINVER 0x0601
#define _WIN32_WINNT 0x0601
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <process.h>
#include <stdint.h>

#include "web_ui.h"

#define APP_MUTEX_NAME L"Local\\MediaHub32_Instance_v1"
#define WM_TRAYICON    (WM_APP + 1)
#define WM_PICKFOLDER  (WM_APP + 2)
#define WM_OPENUI      (WM_APP + 3)

#define ID_TRAY_OPEN   1001
#define ID_TRAY_ADD    1002
#define ID_TRAY_RESCAN 1003
#define ID_TRAY_EXIT   1004

#define MAX_SCAN_DEPTH 8
#define MAX_FOLDERS    64
#define MAX_MEDIA      25000

typedef struct {
    unsigned int id;
    wchar_t full_path[MAX_PATH * 2];
    wchar_t name[MAX_PATH];
    wchar_t folder_name[MAX_PATH];
    char ext[16];
    const char *type; /* "photo", "video", "audio" */
    unsigned long long size;
    long long mtime;
} MediaItem;

static CRITICAL_SECTION g_lock;
static MediaItem *g_items = NULL;
static size_t g_item_count = 0;
static size_t g_item_cap = 0;

static wchar_t g_folders[MAX_FOLDERS][MAX_PATH];
static size_t g_folder_count = 0;

static wchar_t g_config_path[MAX_PATH * 2];
static wchar_t g_port_file_path[MAX_PATH * 2];

static HWND g_hwnd = NULL;
static NOTIFYICONDATAW g_nid;
static SOCKET g_listen_sock = INVALID_SOCKET;
static volatile int g_running = 1;
static unsigned short g_port = 0;

static wchar_t g_picked_path[MAX_PATH];
static int g_pick_ok = 0;

/* ---------------- Utility Helpers ---------------- */

static char *wide_to_utf8(const wchar_t *wstr) {
    if (!wstr) return NULL;
    int len = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, NULL, 0, NULL, NULL);
    if (len <= 0) return NULL;
    char *out = (char *)malloc((size_t)len);
    if (!out) return NULL;
    WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out, len, NULL, NULL);
    return out;
}

static wchar_t *utf8_to_wide(const char *str) {
    if (!str) return NULL;
    int len = MultiByteToWideChar(CP_UTF8, 0, str, -1, NULL, 0);
    if (len <= 0) return NULL;
    wchar_t *out = (wchar_t *)malloc((size_t)len * sizeof(wchar_t));
    if (!out) return NULL;
    MultiByteToWideChar(CP_UTF8, 0, str, -1, out, len);
    return out;
}

static void trim_trailing_slashes(wchar_t *path) {
    size_t len = wcslen(path);
    while (len > 3 && (path[len - 1] == L'\\' || path[len - 1] == L'/')) {
        path[--len] = L'\0';
    }
}

static int file_exists_w(const wchar_t *path) {
    DWORD attr = GetFileAttributesW(path);
    return (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY));
}

static int dir_exists_w(const wchar_t *path) {
    DWORD attr = GetFileAttributesW(path);
    return (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY));
}

static long long filetime_to_unix(const FILETIME *ft) {
    ULARGE_INTEGER ull;
    ull.LowPart = ft->dwLowDateTime;
    ull.HighPart = ft->dwHighDateTime;
    if (ull.QuadPart < 116444736000000000ULL) return 0;
    return (long long)((ull.QuadPart - 116444736000000000ULL) / 10000000ULL);
}

static void get_ext_lower(const wchar_t *name, char *out, size_t out_sz) {
    const wchar_t *dot = wcsrchr(name, L'.');
    if (!dot || dot[1] == L'\0') { out[0] = '\0'; return; }
    size_t i = 0;
    dot++;
    while (dot[i] && i + 1 < out_sz) {
        wchar_t c = dot[i];
        if (c >= L'A' && c <= L'Z') c += (L'a' - L'A');
        out[i] = (c < 128) ? (char)c : '_';
        i++;
    }
    out[i] = '\0';
}

static const char *classify_ext(const char *ext) {
    static const char *photos[] = {"jpg","jpeg","png","gif","webp","bmp","svg","jfif","ico", NULL};
    static const char *videos[] = {"mp4","webm","mkv","avi","mov","wmv","flv","m4v","3gp","mpg","mpeg","ts", NULL};
    static const char *audios[] = {"mp3","wav","ogg","m4a","flac","aac","wma","opus", NULL};
    int i;
    for (i = 0; photos[i]; i++) if (strcmp(ext, photos[i]) == 0) return "photo";
    for (i = 0; videos[i]; i++) if (strcmp(ext, videos[i]) == 0) return "video";
    for (i = 0; audios[i]; i++) if (strcmp(ext, audios[i]) == 0) return "audio";
    return NULL;
}

static const char *mime_for_ext(const char *ext) {
    if (strcmp(ext, "jpg") == 0 || strcmp(ext, "jpeg") == 0 || strcmp(ext, "jfif") == 0) return "image/jpeg";
    if (strcmp(ext, "png") == 0)  return "image/png";
    if (strcmp(ext, "gif") == 0)  return "image/gif";
    if (strcmp(ext, "webp") == 0) return "image/webp";
    if (strcmp(ext, "bmp") == 0)  return "image/bmp";
    if (strcmp(ext, "svg") == 0)  return "image/svg+xml";
    if (strcmp(ext, "ico") == 0)  return "image/x-icon";

    if (strcmp(ext, "mp4") == 0 || strcmp(ext, "m4v") == 0) return "video/mp4";
    if (strcmp(ext, "webm") == 0) return "video/webm";
    if (strcmp(ext, "mov") == 0)  return "video/quicktime";
    if (strcmp(ext, "mkv") == 0)  return "video/x-matroska";
    if (strcmp(ext, "avi") == 0)  return "video/x-msvideo";
    if (strcmp(ext, "wmv") == 0)  return "video/x-ms-wmv";
    if (strcmp(ext, "flv") == 0)  return "video/x-flv";
    if (strcmp(ext, "mpg") == 0 || strcmp(ext, "mpeg") == 0) return "video/mpeg";
    if (strcmp(ext, "3gp") == 0)  return "video/3gpp";
    if (strcmp(ext, "ts") == 0)   return "video/mp2t";

    if (strcmp(ext, "mp3") == 0)  return "audio/mpeg";
    if (strcmp(ext, "wav") == 0)  return "audio/wav";
    if (strcmp(ext, "ogg") == 0 || strcmp(ext, "opus") == 0) return "audio/ogg";
    if (strcmp(ext, "m4a") == 0)  return "audio/mp4";
    if (strcmp(ext, "flac") == 0) return "audio/flac";
    if (strcmp(ext, "aac") == 0)  return "audio/aac";
    if (strcmp(ext, "wma") == 0)  return "audio/x-ms-wma";

    return "application/octet-stream";
}

/* ---------------- Dynamic Buffer ---------------- */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} StrBuf;

static int sb_init(StrBuf *sb, size_t initial) {
    sb->data = (char *)malloc(initial);
    if (!sb->data) return 0;
    sb->len = 0;
    sb->cap = initial;
    sb->data[0] = '\0';
    return 1;
}

static void sb_free(StrBuf *sb) {
    free(sb->data);
    sb->data = NULL;
    sb->len = sb->cap = 0;
}

static int sb_reserve(StrBuf *sb, size_t extra) {
    if (sb->len + extra + 1 <= sb->cap) return 1;
    size_t new_cap = sb->cap ? sb->cap : 4096;
    while (new_cap < sb->len + extra + 1) new_cap *= 2;
    char *p = (char *)realloc(sb->data, new_cap);
    if (!p) return 0;
    sb->data = p;
    sb->cap = new_cap;
    return 1;
}

static void sb_append(StrBuf *sb, const char *s) {
    size_t n = strlen(s);
    if (!sb_reserve(sb, n)) return;
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void sb_append_json_str(StrBuf *sb, const char *utf8) {
    sb_append(sb, "\"");
    if (utf8) {
        const unsigned char *p = (const unsigned char *)utf8;
        while (*p) {
            unsigned char c = *p++;
            if (c == '"') sb_append(sb, "\\\"");
            else if (c == '\\') sb_append(sb, "\\\\");
            else if (c == '\b') sb_append(sb, "\\b");
            else if (c == '\f') sb_append(sb, "\\f");
            else if (c == '\n') sb_append(sb, "\\n");
            else if (c == '\r') sb_append(sb, "\\r");
            else if (c == '\t') sb_append(sb, "\\t");
            else if (c < 0x20) {
                char tmp[8];
                snprintf(tmp, sizeof(tmp), "\\u%04x", c);
                sb_append(sb, tmp);
            } else {
                if (sb_reserve(sb, 1)) {
                    sb->data[sb->len++] = (char)c;
                    sb->data[sb->len] = '\0';
                }
            }
        }
    }
    sb_append(sb, "\"");
}

/* ---------------- Folders & Scanner ---------------- */

static void save_folders_locked(void) {
    FILE *fp = _wfopen(g_config_path, L"wb");
    if (!fp) return;
    for (size_t i = 0; i < g_folder_count; i++) {
        char *u = wide_to_utf8(g_folders[i]);
        if (u) {
            fprintf(fp, "%s\n", u);
            free(u);
        }
    }
    fclose(fp);
}

static int add_folder_unique_locked(const wchar_t *path) {
    if (!path || !path[0] || !dir_exists_w(path)) return 0;
    wchar_t clean[MAX_PATH];
    wcsncpy(clean, path, MAX_PATH - 1);
    clean[MAX_PATH - 1] = L'\0';
    trim_trailing_slashes(clean);

    for (size_t i = 0; i < g_folder_count; i++) {
        if (_wcsicmp(g_folders[i], clean) == 0) return 0;
    }
    if (g_folder_count >= MAX_FOLDERS) return 0;
    wcsncpy(g_folders[g_folder_count], clean, MAX_PATH - 1);
    g_folders[g_folder_count][MAX_PATH - 1] = L'\0';
    g_folder_count++;
    return 1;
}

static void init_paths(void) {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    wchar_t *slash = wcsrchr(exe, L'\\');
    if (slash) slash[1] = L'\0';
    swprintf(g_config_path, MAX_PATH * 2, L"%smediahub_folders.txt", exe);

    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    swprintf(g_port_file_path, MAX_PATH * 2, L"%smediahub32_port.txt", tmp);
}

static void load_or_init_folders(void) {
    EnterCriticalSection(&g_lock);
    g_folder_count = 0;

    if (file_exists_w(g_config_path)) {
        FILE *fp = _wfopen(g_config_path, L"rb");
        if (fp) {
            char line[MAX_PATH * 4];
            while (fgets(line, sizeof(line), fp)) {
                size_t l = strlen(line);
                while (l > 0 && (line[l - 1] == '\r' || line[l - 1] == '\n')) line[--l] = '\0';
                if (l == 0) continue;
                /* Skip UTF-8 BOM if present */
                char *start = line;
                if ((unsigned char)start[0] == 0xEF && (unsigned char)start[1] == 0xBB && (unsigned char)start[2] == 0xBF)
                    start += 3;
                wchar_t *w = utf8_to_wide(start);
                if (w) {
                    add_folder_unique_locked(w);
                    free(w);
                }
            }
            fclose(fp);
        }
    } else {
        /* First run: auto-link default Windows Pictures / Videos / Music folders */
        int csids[3] = { CSIDL_MYPICTURES, CSIDL_MYVIDEO, CSIDL_MYMUSIC };
        for (int i = 0; i < 3; i++) {
            wchar_t p[MAX_PATH];
            if (SUCCEEDED(SHGetFolderPathW(NULL, csids[i], NULL, SHGFP_TYPE_CURRENT, p))) {
                add_folder_unique_locked(p);
            }
        }
        if (g_folder_count > 0) save_folders_locked();
    }
    LeaveCriticalSection(&g_lock);
}

static void push_item_locked(const wchar_t *full, const wchar_t *name, const wchar_t *folder_label,
                             const char *ext, const char *type, unsigned long long size, long long mtime) {
    if (g_item_count >= MAX_MEDIA) return;
    if (g_item_count == g_item_cap) {
        size_t new_cap = g_item_cap ? g_item_cap * 2 : 512;
        MediaItem *p = (MediaItem *)realloc(g_items, new_cap * sizeof(MediaItem));
        if (!p) return;
        g_items = p;
        g_item_cap = new_cap;
    }
    MediaItem *it = &g_items[g_item_count];
    it->id = (unsigned int)(g_item_count + 1);
    wcsncpy(it->full_path, full, MAX_PATH * 2 - 1);
    it->full_path[MAX_PATH * 2 - 1] = L'\0';
    wcsncpy(it->name, name, MAX_PATH - 1);
    it->name[MAX_PATH - 1] = L'\0';
    wcsncpy(it->folder_name, folder_label, MAX_PATH - 1);
    it->folder_name[MAX_PATH - 1] = L'\0';
    strncpy(it->ext, ext, sizeof(it->ext) - 1);
    it->ext[sizeof(it->ext) - 1] = '\0';
    it->type = type;
    it->size = size;
    it->mtime = mtime;
    g_item_count++;
}

static void scan_dir_recursive(const wchar_t *dir, const wchar_t *folder_label, int depth) {
    if (depth > MAX_SCAN_DEPTH || !g_running) return;
    wchar_t pattern[MAX_PATH * 2];
    int n = swprintf(pattern, MAX_PATH * 2, L"%s\\*", dir);
    if (n <= 0 || n >= MAX_PATH * 2) return;

    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return;

    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        if (fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) continue;

        wchar_t full[MAX_PATH * 2];
        int fn = swprintf(full, MAX_PATH * 2, L"%s\\%s", dir, fd.cFileName);
        if (fn <= 0 || fn >= MAX_PATH * 2) continue;

        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            scan_dir_recursive(full, fd.cFileName, depth + 1);
        } else {
            char ext[16];
            get_ext_lower(fd.cFileName, ext, sizeof(ext));
            const char *type = classify_ext(ext);
            if (type) {
                unsigned long long sz = ((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
                long long mt = filetime_to_unix(&fd.ftLastWriteTime);
                push_item_locked(full, fd.cFileName, folder_label, ext, type, sz, mt);
            }
        }
    } while (FindNextFileW(h, &fd) && g_item_count < MAX_MEDIA);

    FindClose(h);
}

static void rescan_library(void) {
    EnterCriticalSection(&g_lock);
    g_item_count = 0;
    for (size_t i = 0; i < g_folder_count; i++) {
        const wchar_t *base = wcsrchr(g_folders[i], L'\\');
        const wchar_t *label = (base && base[1]) ? base + 1 : g_folders[i];
        scan_dir_recursive(g_folders[i], label, 0);
    }
    LeaveCriticalSection(&g_lock);
}

static int find_item_by_id_locked(unsigned int id, MediaItem *out) {
    if (id == 0 || id > g_item_count) return 0;
    MediaItem *it = &g_items[id - 1];
    if (it->id == id) {
        *out = *it;
        return 1;
    }
    return 0;
}

/* ---------------- HTTP Helpers ---------------- */

static int send_all(SOCKET s, const char *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int chunk = (len - sent > 65536) ? 65536 : (int)(len - sent);
        int n = send(s, buf + sent, chunk, 0);
        if (n <= 0) return 0;
        sent += (size_t)n;
    }
    return 1;
}

static void send_response(SOCKET s, const char *status, const char *ctype, const char *body, size_t body_len) {
    char hdr[512];
    int hlen = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %lu\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n\r\n",
        status, ctype, (unsigned long)body_len);
    if (hlen > 0) send_all(s, hdr, (size_t)hlen);
    if (body && body_len > 0) send_all(s, body, body_len);
}

static void send_json(SOCKET s, const char *status, const char *json) {
    send_response(s, status, "application/json; charset=utf-8", json, strlen(json));
}

/* Minimal JSON string field extractor for {"key":"value"} */
static int json_get_string(const char *json, const char *key, char *out, size_t out_sz) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return 0;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == ':' || *p == '\r' || *p == '\n') p++;
    if (*p != '"') return 0;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < out_sz) {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'n') out[i++] = '\n';
            else if (*p == 'r') out[i++] = '\r';
            else if (*p == 't') out[i++] = '\t';
            else out[i++] = *p;
            p++;
        } else {
            out[i++] = *p++;
        }
    }
    out[i] = '\0';
    return 1;
}

static unsigned int json_get_uint(const char *json, const char *key) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return 0;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == ':' || *p == '\r' || *p == '\n') p++;
    if (*p == '"') p++;
    return (unsigned int)strtoul(p, NULL, 10);
}

static void serve_media_file(SOCKET s, const char *req_hdrs, unsigned int id) {
    MediaItem item;
    EnterCriticalSection(&g_lock);
    int found = find_item_by_id_locked(id, &item);
    LeaveCriticalSection(&g_lock);
    if (!found) {
        send_response(s, "404 Not Found", "text/plain", "Not Found", 9);
        return;
    }

    HANDLE hf = CreateFileW(item.full_path, GENERIC_READ, FILE_SHARE_READ, NULL,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        send_response(s, "404 Not Found", "text/plain", "File unavailable", 16);
        return;
    }

    LARGE_INTEGER fsz;
    if (!GetFileSizeEx(hf, &fsz) || fsz.QuadPart < 0) {
        CloseHandle(hf);
        send_response(s, "500 Internal Server Error", "text/plain", "Size error", 10);
        return;
    }
    unsigned long long total = (unsigned long long)fsz.QuadPart;
    unsigned long long start = 0;
    unsigned long long end = (total > 0) ? total - 1 : 0;
    int is_partial = 0;

    /* Parse Range: bytes=start-end (case-insensitive) */
    const char *rp = req_hdrs;
    while (*rp) {
        if ((rp == req_hdrs || rp[-1] == '\n') && _strnicmp(rp, "Range:", 6) == 0) {
            const char *bp = strstr(rp, "bytes=");
            if (bp) {
                bp += 6;
                if (*bp >= '0' && *bp <= '9') {
                    start = _strtoui64(bp, NULL, 10);
                    const char *dash = strchr(bp, '-');
                    if (dash && dash[1] >= '0' && dash[1] <= '9') {
                        end = _strtoui64(dash + 1, NULL, 10);
                    }
                    is_partial = 1;
                } else if (*bp == '-') {
                    unsigned long long suffix = _strtoui64(bp + 1, NULL, 10);
                    if (suffix < total) start = total - suffix;
                    else start = 0;
                    is_partial = 1;
                }
            }
            break;
        }
        rp++;
    }

    if (total == 0) {
        start = end = 0;
        is_partial = 0;
    } else if (start >= total) {
        CloseHandle(hf);
        char h416[256];
        snprintf(h416, sizeof(h416),
            "HTTP/1.1 416 Range Not Satisfiable\r\n"
            "Content-Range: bytes */%llu\r\n"
            "Content-Length: 0\r\nConnection: close\r\n\r\n", total);
        send_all(s, h416, strlen(h416));
        return;
    }
    if (end >= total) end = total - 1;
    unsigned long long content_len = (total > 0) ? (end - start + 1) : 0;

    const char *ctype = mime_for_ext(item.ext);
    char hdr[512];
    int hlen;
    if (is_partial) {
        hlen = snprintf(hdr, sizeof(hdr),
            "HTTP/1.1 206 Partial Content\r\n"
            "Content-Type: %s\r\n"
            "Accept-Ranges: bytes\r\n"
            "Content-Range: bytes %llu-%llu/%llu\r\n"
            "Content-Length: %llu\r\n"
            "Cache-Control: public, max-age=3600\r\n"
            "Connection: close\r\n\r\n",
            ctype, start, end, total, content_len);
    } else {
        hlen = snprintf(hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: %s\r\n"
            "Accept-Ranges: bytes\r\n"
            "Content-Length: %llu\r\n"
            "Cache-Control: public, max-age=3600\r\n"
            "Connection: close\r\n\r\n",
            ctype, content_len);
    }
    if (hlen > 0) send_all(s, hdr, (size_t)hlen);

    if (content_len > 0) {
        LARGE_INTEGER pos;
        pos.QuadPart = (LONGLONG)start;
        SetFilePointerEx(hf, pos, NULL, FILE_BEGIN);

        char *buf = (char *)malloc(65536);
        if (buf) {
            unsigned long long remaining = content_len;
            while (remaining > 0 && g_running) {
                DWORD to_read = (remaining > 65536) ? 65536 : (DWORD)remaining;
                DWORD got = 0;
                if (!ReadFile(hf, buf, to_read, &got, NULL) || got == 0) break;
                if (!send_all(s, buf, got)) break;
                remaining -= got;
            }
            free(buf);
        }
    }

    CloseHandle(hf);
}

static void handle_client(SOCKET s) {
    DWORD timeout = 15000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout, sizeof(timeout));

    char req[16384];
    int total = 0;
    char *hdr_end = NULL;
    while (total < (int)sizeof(req) - 1) {
        int n = recv(s, req + total, (int)sizeof(req) - 1 - total, 0);
        if (n <= 0) break;
        total += n;
        req[total] = '\0';
        hdr_end = strstr(req, "\r\n\r\n");
        if (hdr_end) break;
    }
    if (!hdr_end) { closesocket(s); return; }

    /* Read POST body if Content-Length present */
    int content_len = 0;
    const char *cl = req;
    while (cl < hdr_end) {
        if ((cl == req || cl[-1] == '\n') && _strnicmp(cl, "Content-Length:", 15) == 0) {
            content_len = atoi(cl + 15);
            break;
        }
        cl++;
    }
    char *body = hdr_end + 4;
    int body_have = total - (int)(body - req);
    while (content_len > 0 && body_have < content_len && total < (int)sizeof(req) - 1) {
        int n = recv(s, req + total, (int)sizeof(req) - 1 - total, 0);
        if (n <= 0) break;
        total += n;
        body_have += n;
        req[total] = '\0';
    }

    /* Parse request line */
    char method[16] = {0}, path[2048] = {0};
    sscanf(req, "%15s %2047s", method, path);

    /* Route: GET / */
    if (strcmp(method, "GET") == 0 && (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0)) {
        send_response(s, "200 OK", "text/html; charset=utf-8", (const char *)WEB_UI_DATA, WEB_UI_LEN);
    }
    /* Route: GET /api/library */
    else if (strcmp(method, "GET") == 0 && strncmp(path, "/api/library", 12) == 0) {
        if (strstr(path, "rescan=1")) rescan_library();
        StrBuf sb;
        if (sb_init(&sb, 32768)) {
            sb_append(&sb, "{\"items\":[");
            EnterCriticalSection(&g_lock);
            for (size_t i = 0; i < g_item_count; i++) {
                MediaItem *it = &g_items[i];
                if (i > 0) sb_append(&sb, ",");
                char num[160];
                snprintf(num, sizeof(num), "{\"id\":%u,\"name\":", it->id);
                sb_append(&sb, num);
                char *un = wide_to_utf8(it->name);
                sb_append_json_str(&sb, un ? un : "");
                free(un);

                sb_append(&sb, ",\"folder\":");
                char *uf = wide_to_utf8(it->folder_name);
                sb_append_json_str(&sb, uf ? uf : "");
                free(uf);

                snprintf(num, sizeof(num),
                    ",\"type\":\"%s\",\"ext\":\"%s\",\"size\":%llu,\"mtime\":%lld,\"url\":\"/api/media?id=%u\"}",
                    it->type, it->ext, it->size, it->mtime, it->id);
                sb_append(&sb, num);
            }
            LeaveCriticalSection(&g_lock);
            sb_append(&sb, "]}");
            send_json(s, "200 OK", sb.data);
            sb_free(&sb);
        } else {
            send_json(s, "500 Internal Server Error", "{\"items\":[]}");
        }
    }
    /* Route: GET /api/folders */
    else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/folders") == 0) {
        StrBuf sb;
        if (sb_init(&sb, 4096)) {
            sb_append(&sb, "{\"folders\":[");
            EnterCriticalSection(&g_lock);
            for (size_t i = 0; i < g_folder_count; i++) {
                if (i > 0) sb_append(&sb, ",");
                char *u = wide_to_utf8(g_folders[i]);
                sb_append_json_str(&sb, u ? u : "");
                free(u);
            }
            LeaveCriticalSection(&g_lock);
            sb_append(&sb, "]}");
            send_json(s, "200 OK", sb.data);
            sb_free(&sb);
        }
    }
    /* Route: GET /api/media?id=N */
    else if (strcmp(method, "GET") == 0 && strncmp(path, "/api/media", 10) == 0) {
        const char *qp = strstr(path, "id=");
        unsigned int id = qp ? (unsigned int)strtoul(qp + 3, NULL, 10) : 0;
        serve_media_file(s, req, id);
    }
    /* Route: POST /api/pick-folder */
    else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/pick-folder") == 0) {
        g_pick_ok = 0;
        g_picked_path[0] = L'\0';
        if (g_hwnd) SendMessageW(g_hwnd, WM_PICKFOLDER, 0, 0);
        if (g_pick_ok && g_picked_path[0]) {
            EnterCriticalSection(&g_lock);
            int added = add_folder_unique_locked(g_picked_path);
            if (added) save_folders_locked();
            LeaveCriticalSection(&g_lock);
            send_json(s, "200 OK", added ? "{\"added\":true}" : "{\"added\":false}");
        } else {
            send_json(s, "200 OK", "{\"added\":false}");
        }
    }
    /* Route: POST /api/remove-folder */
    else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/remove-folder") == 0) {
        char p_utf8[MAX_PATH * 4];
        if (json_get_string(body, "path", p_utf8, sizeof(p_utf8))) {
            wchar_t *pw = utf8_to_wide(p_utf8);
            if (pw) {
                trim_trailing_slashes(pw);
                EnterCriticalSection(&g_lock);
                for (size_t i = 0; i < g_folder_count; i++) {
                    if (_wcsicmp(g_folders[i], pw) == 0) {
                        for (size_t j = i; j + 1 < g_folder_count; j++) {
                            wcscpy(g_folders[j], g_folders[j + 1]);
                        }
                        g_folder_count--;
                        save_folders_locked();
                        break;
                    }
                }
                LeaveCriticalSection(&g_lock);
                free(pw);
            }
        }
        send_json(s, "200 OK", "{\"ok\":true}");
    }
    /* Route: POST /api/open-external */
    else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/open-external") == 0) {
        unsigned int id = json_get_uint(body, "id");
        MediaItem item;
        EnterCriticalSection(&g_lock);
        int found = find_item_by_id_locked(id, &item);
        LeaveCriticalSection(&g_lock);
        if (found) {
            ShellExecuteW(NULL, L"open", item.full_path, NULL, NULL, SW_SHOWNORMAL);
            send_json(s, "200 OK", "{\"ok\":true}");
        } else {
            send_json(s, "404 Not Found", "{\"ok\":false}");
        }
    }
    /* Route: POST /api/reveal */
    else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/reveal") == 0) {
        unsigned int id = json_get_uint(body, "id");
        MediaItem item;
        EnterCriticalSection(&g_lock);
        int found = find_item_by_id_locked(id, &item);
        LeaveCriticalSection(&g_lock);
        if (found) {
            wchar_t args[MAX_PATH * 2 + 32];
            swprintf(args, MAX_PATH * 2 + 32, L"/select,\"%s\"", item.full_path);
            ShellExecuteW(NULL, L"open", L"explorer.exe", args, NULL, SW_SHOWNORMAL);
            send_json(s, "200 OK", "{\"ok\":true}");
        } else {
            send_json(s, "404 Not Found", "{\"ok\":false}");
        }
    }
    else {
        send_response(s, "404 Not Found", "text/plain", "Not Found", 9);
    }

    closesocket(s);
}

static unsigned __stdcall client_thread(void *arg) {
    SOCKET s = (SOCKET)(uintptr_t)arg;
    handle_client(s);
    return 0;
}

static unsigned __stdcall server_thread(void *arg) {
    (void)arg;
    while (g_running) {
        SOCKET c = accept(g_listen_sock, NULL, NULL);
        if (c == INVALID_SOCKET) {
            if (!g_running) break;
            continue;
        }
        HANDLE ht = (HANDLE)_beginthreadex(NULL, 0, client_thread, (void *)(uintptr_t)c, 0, NULL);
        if (ht) CloseHandle(ht);
        else closesocket(c);
    }
    return 0;
}

/* ---------------- Browser App Launcher ---------------- */

static void open_app_window(unsigned short port) {
    wchar_t url[128];
    swprintf(url, 128, L"http://127.0.0.1:%u/", (unsigned int)port);

    wchar_t localapp[MAX_PATH] = {0};
    SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, SHGFP_TYPE_CURRENT, localapp);

    wchar_t candidates[6][MAX_PATH];
    int count = 0;
    wcscpy(candidates[count++], L"C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe");
    wcscpy(candidates[count++], L"C:\\Program Files (x86)\\Google\\Chrome\\Application\\chrome.exe");
    if (localapp[0]) swprintf(candidates[count++], MAX_PATH, L"%s\\Google\\Chrome\\Application\\chrome.exe", localapp);
    wcscpy(candidates[count++], L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe");
    wcscpy(candidates[count++], L"C:\\Program Files\\Microsoft\\Edge\\Application\\msedge.exe");
    wcscpy(candidates[count++], L"C:\\Program Files\\BraveSoftware\\Brave-Browser\\Application\\brave.exe");

    for (int i = 0; i < count; i++) {
        if (file_exists_w(candidates[i])) {
            wchar_t args[256];
            swprintf(args, 256, L"--app=%s --window-size=1220,760", url);
            HINSTANCE r = ShellExecuteW(NULL, L"open", candidates[i], args, NULL, SW_SHOWNORMAL);
            if ((INT_PTR)r > 32) return;
        }
    }

    ShellExecuteW(NULL, L"open", url, NULL, NULL, SW_SHOWNORMAL);
}

/* ---------------- Native Folder Picker & Tray ---------------- */

static int pick_folder_dialog(HWND owner, wchar_t *out_path) {
    BROWSEINFOW bi;
    ZeroMemory(&bi, sizeof(bi));
    bi.hwndOwner = owner;
    bi.lpszTitle = L"اختر مجلد الصور أو الفيديوهات أو الأغاني — MediaHub 32";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_EDITBOX;

    LPITEMIDLIST pidl = SHBrowseForFolderW(&bi);
    if (!pidl) return 0;
    BOOL ok = SHGetPathFromIDListW(pidl, out_path);
    CoTaskMemFree(pidl);
    return ok ? 1 : 0;
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_PICKFOLDER: {
            SetForegroundWindow(hwnd);
            g_pick_ok = pick_folder_dialog(hwnd, g_picked_path);
            return 0;
        }
        case WM_OPENUI: {
            open_app_window(g_port);
            return 0;
        }
        case WM_TRAYICON: {
            if (lp == WM_LBUTTONDBLCLK) {
                open_app_window(g_port);
            } else if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) {
                POINT pt;
                GetCursorPos(&pt);
                HMENU menu = CreatePopupMenu();
                AppendMenuW(menu, MF_STRING, ID_TRAY_OPEN,   L"فتح ميديا هَب 32");
                AppendMenuW(menu, MF_STRING, ID_TRAY_ADD,    L"إضافة مجلد...");
                AppendMenuW(menu, MF_STRING, ID_TRAY_RESCAN, L"تحديث المكتبة");
                AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
                AppendMenuW(menu, MF_STRING, ID_TRAY_EXIT,   L"خروج");
                SetForegroundWindow(hwnd);
                TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hwnd, NULL);
                DestroyMenu(menu);
            }
            return 0;
        }
        case WM_COMMAND: {
            switch (LOWORD(wp)) {
                case ID_TRAY_OPEN:
                    open_app_window(g_port);
                    break;
                case ID_TRAY_ADD: {
                    wchar_t picked[MAX_PATH];
                    if (pick_folder_dialog(hwnd, picked)) {
                        EnterCriticalSection(&g_lock);
                        if (add_folder_unique_locked(picked)) save_folders_locked();
                        LeaveCriticalSection(&g_lock);
                        rescan_library();
                        open_app_window(g_port);
                    }
                    break;
                }
                case ID_TRAY_RESCAN:
                    rescan_library();
                    break;
                case ID_TRAY_EXIT:
                    DestroyWindow(hwnd);
                    break;
            }
            return 0;
        }
        case WM_DESTROY:
            g_running = 0;
            Shell_NotifyIconW(NIM_DELETE, &g_nid);
            if (g_listen_sock != INVALID_SOCKET) {
                closesocket(g_listen_sock);
                g_listen_sock = INVALID_SOCKET;
            }
            DeleteFileW(g_port_file_path);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE hPrev, LPWSTR cmdLine, int showCmd) {
    (void)hPrev; (void)cmdLine; (void)showCmd;

    init_paths();

    /* Single instance check: if already running, re-open UI and exit */
    HANDLE hMutex = CreateMutexW(NULL, TRUE, APP_MUTEX_NAME);
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (file_exists_w(g_port_file_path)) {
            FILE *fp = _wfopen(g_port_file_path, L"rb");
            if (fp) {
                unsigned int p = 0;
                if (fscanf(fp, "%u", &p) == 1 && p > 0 && p < 65536) {
                    open_app_window((unsigned short)p);
                }
                fclose(fp);
            }
        }
        if (hMutex) CloseHandle(hMutex);
        return 0;
    }

    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    InitializeCriticalSection(&g_lock);

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        MessageBoxW(NULL, L"تعذّر تشغيل خادم الشبكة المحلي (Winsock2).", L"MediaHub 32", MB_ICONERROR);
        return 1;
    }

    /* Create local-only HTTP server socket on 127.0.0.1 */
    g_listen_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (g_listen_sock == INVALID_SOCKET) {
        WSACleanup();
        return 1;
    }
    struct sockaddr_in addr;
    ZeroMemory(&addr, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(0); /* ephemeral free port */

    if (bind(g_listen_sock, (struct sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR ||
        listen(g_listen_sock, 32) == SOCKET_ERROR) {
        closesocket(g_listen_sock);
        WSACleanup();
        MessageBoxW(NULL, L"تعذّر حجز منفذ محلي للبرنامج.", L"MediaHub 32", MB_ICONERROR);
        return 1;
    }

    int alen = sizeof(addr);
    getsockname(g_listen_sock, (struct sockaddr *)&addr, &alen);
    g_port = ntohs(addr.sin_port);

    /* Save active port for single-instance relaunch */
    FILE *pf = _wfopen(g_port_file_path, L"wb");
    if (pf) { fprintf(pf, "%u\n", (unsigned int)g_port); fclose(pf); }

    /* Load folders & initial scan */
    load_or_init_folders();
    rescan_library();

    /* Register hidden window for tray icon & UI-thread dialogs */
    WNDCLASSW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"MediaHub32TrayClass";
    wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(1));
    RegisterClassW(&wc);

    g_hwnd = CreateWindowExW(0, wc.lpszClassName, L"MediaHub 32", WS_OVERLAPPEDWINDOW,
                             CW_USEDEFAULT, CW_USEDEFAULT, 300, 120, NULL, NULL, hInst, NULL);
    if (!g_hwnd) {
        WSACleanup();
        CoUninitialize();
        if (hMutex) CloseHandle(hMutex);
        return 1;
    }

    ZeroMemory(&g_nid, sizeof(g_nid));
    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = g_hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAYICON;
    g_nid.hIcon = wc.hIcon ? wc.hIcon : LoadIconW(NULL, IDI_APPLICATION);
    wcscpy(g_nid.szTip, L"ميديا هَب 32 — صور • فيديو • أغاني");
    Shell_NotifyIconW(NIM_ADD, &g_nid);

    /* Start background HTTP server thread */
    HANDLE hServer = (HANDLE)_beginthreadex(NULL, 0, server_thread, NULL, 0, NULL);

    /* Open the sleek app window immediately */
    open_app_window(g_port);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (hServer) {
        WaitForSingleObject(hServer, 1500);
        CloseHandle(hServer);
    }

    EnterCriticalSection(&g_lock);
    free(g_items);
    g_items = NULL;
    g_item_count = g_item_cap = 0;
    LeaveCriticalSection(&g_lock);

    DeleteCriticalSection(&g_lock);
    WSACleanup();
    CoUninitialize();
    if (hMutex) CloseHandle(hMutex);
    return 0;
}
