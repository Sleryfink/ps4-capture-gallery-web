/*
 * PS4 Capture Gallery Web — single-payload gallery server.
 *
 * SPDX-License-Identifier: GPL-3.0-only
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, version 3. See the LICENSE file.
 *
 * LEGACY BUILD (SDK PIE ELF, `make ps4`): kept for older firmware and
 * host tests; the supported console payload is the freestanding .bin
 * in src/bin_main.c (`make bin`), which also launches on firmware 14.02.
 *
 * One PIE ELF payload. Serves:
 *   GET  /                gallery page (embedded, see gallery_page.h)
 *   GET  /api/list        JSON list of captures (photo + video + thumbnails)
 *   GET  /media?p=<path>  file bytes with HTTP Range (video playback/seek)
 *   HEAD /media?p=<path>  headers only
 *   GET  /stop            stop the server (used by the installer)
 *
 * Access is restricted to an explicit whitelist of directories under
 * /user/av_contents/. No writes, no directory traversal, GET/HEAD only.
 * Test with -DHOST_TEST on a desktop OS (POSIX sockets are identical);
 * -DGALLERY_PORT overrides the listen port (default 8880).
 * -DPS4_FS_PREFIX prepends a path prefix (host tests point it at fixtures).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <semaphore.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <arpa/inet.h>
#include <netinet/in.h>

#include "gallery_page.h"

#ifndef GALLERY_PORT
#define GALLERY_PORT 8880
#endif
/* Version tag read by the PKG installer app to detect payload updates
 * (see pkg/launcher.c). Keep in sync with the GitHub release tag. */
#ifndef GALLERY_VERSION
#define GALLERY_VERSION "1.0.0"
#endif
__attribute__((used)) static const char gallery_version_tag[] =
    "PS4_GALLERY_VERSION=" GALLERY_VERSION;
#ifndef PS4_FS_PREFIX
#define PS4_FS_PREFIX ""
#endif

static const char *ALLOWED[] = {
    "/user/av_contents/photo/NPXS20001/",
    "/user/av_contents/video/NPXS20001/",
    "/user/av_contents/thumbnails/photo/NPXS20001/",
    "/user/av_contents/thumbnails/video/NPXS20001/",
};
#define N_ALLOWED (sizeof(ALLOWED) / sizeof(ALLOWED[0]))

static const char *PHOTO_ROOT = "/user/av_contents/photo/NPXS20001";
static const char *VIDEO_ROOT = "/user/av_contents/video/NPXS20001";

/* ---------------- small helpers ---------------- */

/* Bounded concurrency: the console server spawns one thread per client,
 * so cap in-flight handlers instead of letting a browser pile up threads. */
static sem_t g_slots;
static int g_slots_ready = 0;
static volatile sig_atomic_t g_stop = 0;
static int g_listen_fd = -1;

static int send_all(int fd, const void *buf, size_t len) {
    const char *p = (const char *)buf;
    size_t sent = 0;
    while (sent < len) {
#ifdef MSG_NOSIGNAL
        ssize_t n = send(fd, p + sent, len - sent, MSG_NOSIGNAL);
#else
        ssize_t n = send(fd, p + sent, len - sent, 0);
#endif
        if (n <= 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

static int has_ext(const char *path, const char *ext) {
    size_t n = strlen(path), e = strlen(ext);
    return n > e && strcasecmp(path + n - e, ext) == 0;
}

static int is_media_path(const char *path) {
    return has_ext(path, ".jpg") || has_ext(path, ".jpeg") ||
           has_ext(path, ".png") || has_ext(path, ".mp4");
}

static const char *mime_for(const char *path) {
    if (has_ext(path, ".mp4")) return "video/mp4";
    if (has_ext(path, ".png")) return "image/png";
    return "image/jpeg";
}

static int hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(const char *src, char *dst, size_t cap) {
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 1 < cap; i++) {
        if (src[i] == '%' && src[i + 1] && src[i + 2]) {
            int hi = hexval((unsigned char)src[i + 1]);
            int lo = hexval((unsigned char)src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                dst[j++] = (char)((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        dst[j++] = (src[i] == '+') ? ' ' : src[i];
    }
    dst[j] = '\0';
}

static int send_status(int fd, int code, const char *reason, const char *ctype,
                       long long length, const char *extra) {
    char head[1024];
    int n = snprintf(head, sizeof(head),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %lld\r\n"
        "Cache-Control: no-store\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Connection: close\r\n"
        "%s\r\n",
        code, reason, ctype, length, extra ? extra : "");
    return send_all(fd, head, (size_t)n);
}

static int send_simple(int fd, int code, const char *reason, const char *body) {
    if (send_status(fd, code, reason, "text/plain; charset=utf-8",
                    (long long)strlen(body), NULL) < 0) return -1;
    return send_all(fd, body, strlen(body));
}

/* ---------------- whitelist ---------------- */

static int allowed_path(const char *path) {
    if (strstr(path, "..") != NULL) return 0;
    if (strchr(path, '\\') != NULL) return 0;
    for (size_t i = 0; i < N_ALLOWED; i++) {
        size_t n = strlen(ALLOWED[i]);
        if (strncmp(path, ALLOWED[i], n) == 0) return 1;
    }
    return 0;
}

/* ---------------- range ---------------- */

/*
 * Parse a single Range header found in `req` (the whole raw request).
 * Size is only used for validation/clamping when known; the caller passes
 * a huge size while parsing headers and clamps against the real file size.
 * Suffix ranges ("bytes=-N") are encoded as a negative *first (-N).
 * Returns 1 if a valid range was found.
 */
static int parse_range(const char *req, long long size, long long *first, long long *last) {
    const char *line = req;
    while (line && *line) {
        const char *nl = strchr(line, '\n');
        size_t len = nl ? (size_t)(nl - line) : strlen(line);
        if (len >= 6 && strncasecmp(line, "Range:", 6) == 0) {
            const char *v = line + 6;
            while ((size_t)(v - line) < len && (*v == ' ' || *v == '\t')) v++;
            if (len - (size_t)(v - line) < 7 || strncmp(v, "bytes=", 6) != 0) return 0;
            v += 6;
            const char *dash = NULL;
            for (const char *c = v; c < line + len; c++) if (*c == '-') { dash = c; break; }
            if (!dash) return 0;
            char left[24] = {0}, right[24] = {0};
            size_t l = (size_t)(dash - v);
            size_t r = len - (size_t)(dash + 1 - line);
            if (l >= sizeof(left) || r >= sizeof(right)) return 0;
            memcpy(left, v, l);
            memcpy(right, dash + 1, r);
            while (r > 0 && (right[r - 1] == '\r' || right[r - 1] == ' ')) right[--r] = '\0';
            if (left[0] == '\0') {
                /* suffix range: encode as negative first (-N) for the caller */
                long long suffix = strtoll(right, NULL, 10);
                if (suffix <= 0) return 0;
                *first = -suffix;
                *last = size - 1;
                return 1;
            }
            long long start = strtoll(left, NULL, 10);
            if (start < 0 || start >= size) return 0;
            *first = start;
            *last = right[0] ? strtoll(right, NULL, 10) : size - 1;
            if (*last < *first) return 0;
            if (*last >= size) *last = size - 1;
            return 1;
        }
        if (!nl) break;
        line = nl + 1;
    }
    return 0;
}

/* ---------------- gallery listing (JSON) ---------------- */

typedef struct {
    char *buf;
    size_t len, cap;
    int first;
} jsonbuf_t;

static int jb_put(jsonbuf_t *j, const char *s, size_t n) {
    if (j->len + n + 1 > j->cap) {
        size_t nc = (j->len + n + 1) * 2 + 8192;
        char *nb = realloc(j->buf, nc);
        if (!nb) return -1;
        j->buf = nb;
        j->cap = nc;
    }
    memcpy(j->buf + j->len, s, n);
    j->len += n;
    j->buf[j->len] = '\0';
    return 0;
}

static int jb_puts(jsonbuf_t *j, const char *s) { return jb_put(j, s, strlen(s)); }

static int jb_jsonstr(jsonbuf_t *j, const char *s) {
    if (jb_puts(j, "\"") < 0) return -1;
    for (const char *p = s; *p; p++) {
        if (*p == '"' || *p == '\\') {
            char esc[2] = {'\\', *p};
            if (jb_put(j, esc, 2) < 0) return -1;
        } else if ((unsigned char)*p < 0x20) {
            char tmp[8];
            int n = snprintf(tmp, sizeof(tmp), "\\u%04x", (unsigned char)*p);
            if (jb_put(j, tmp, (size_t)n) < 0) return -1;
        } else {
            if (jb_put(j, p, 1) < 0) return -1;
        }
    }
    return jb_puts(j, "\"");
}

static void game_of(const char *path, char *buf, size_t cap) {
    /* /user/av_contents/<kind>/NPXS20001/<GAME>/... */
    const char *root = strstr(path, "/NPXS20001/");
    if (!root || cap < 2) { snprintf(buf, cap, "other"); return; }
    const char *g = root + strlen("/NPXS20001/");
    size_t i = 0;
    while (g[i] && g[i] != '/' && i + 1 < cap) { buf[i] = g[i]; i++; }
    buf[i] = '\0';
    if (!buf[0]) snprintf(buf, cap, "other");
}


/* Title stored in the capture sidecar .dat at offset 0x44:
 * "<Title>_<YYYYMMDDHHMMSS>" NUL-terminated. This is how the system
 * Capture Gallery knows the game name even after the game is deleted. */
static void title_from_dat(const char *media_path, char *buf, size_t cap) {
    buf[0] = '\0';
    const char *slash = strrchr(media_path, '/');
    const char *dot = strrchr(media_path, '.');
    if (!slash || !dot || dot < slash) return;
    char dat[512];
    size_t stem = (size_t)(dot - media_path);
    if (stem + 5 >= sizeof(dat)) return;
    memcpy(dat, media_path, stem);
    memcpy(dat + stem, ".dat", 5);
    int fd = open(dat, O_RDONLY, 0);
    if (fd < 0) return;
    /* Sidecars are small (~592 bytes). Read sequentially (no lseek:
     * some libc builds return errors that break offset reads). */
    char raw[1024];
    ssize_t n = read(fd, raw, sizeof(raw) - 1);
    close(fd);
    if (n <= 0) return;
    raw[n] = '\0';

    /* Find the longest printable run: "Title_YYYYMMDDHHMMSS". */
    const char *best = NULL;
    size_t bestlen = 0;
    for (ssize_t k = 0; k < n; ) {
        unsigned char c = (unsigned char)raw[k];
        if (c >= 0x20 && c < 0x7f) {
            ssize_t st = k;
            while (k < n) {
                unsigned char d = (unsigned char)raw[k];
                if (d < 0x20 || d >= 0x7f) break;
                k++;
            }
            if ((size_t)(k - st) > bestlen) { best = raw + st; bestlen = (size_t)(k - st); }
        } else {
            k++;
        }
    }
    if (!best || bestlen < 3) return;

    char title[256];
    size_t len = bestlen < sizeof(title) - 1 ? bestlen : sizeof(title) - 1;
    memcpy(title, best, len);
    title[len] = '\0';
    /* strip trailing _YYYYMMDDHHMMSS */
    if (len > 15 && title[len - 15] == '_') {
        int digits = 1;
        for (size_t k = len - 14; k < len; k++)
            if (title[k] < '0' || title[k] > '9') digits = 0;
        if (digits) { title[len - 15] = '\0'; len -= 15; }
    }
    /* pure timestamp: system captures have no game name */
    {
        int all_digits = len > 0;
        for (size_t k = 0; k < len; k++)
            if (title[k] < '0' || title[k] > '9') all_digits = 0;
        if (all_digits) return;
    }
    size_t j = 0;
    for (size_t k = 0; title[k] && j + 1 < cap; k++) {
        unsigned char c = (unsigned char)title[k];
        buf[j++] = (c < 0x20) ? ' ' : (char)c;
    }
    buf[j] = '\0';
    while (j > 0 && buf[j - 1] == ' ') buf[--j] = '\0';
}

/* Walk one capture tree, append media entries to JSON array. Depth <= 5. */
static void walk_tree(jsonbuf_t *j, const char *dir, const char *thumb_root,
                      char type, int depth) {
    if (depth > 5) return;
    DIR *dp = opendir(dir);
    if (!dp) return;
    struct dirent *ent;
    while ((ent = readdir(dp)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        char full[512];
        int fl = snprintf(full, sizeof(full), "%s/%s", dir, ent->d_name);
        if (fl <= 0 || fl >= (int)sizeof(full)) continue;
        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            walk_tree(j, full, thumb_root, type, depth + 1);
            continue;
        }
        if (!is_media_path(full)) continue;

        /* thumbnail: same relative path under thumbnails tree + ".jpg" */
        char thumb[512] = "";
        const char *emit = full + strlen(PS4_FS_PREFIX);
        const char *roots[2] = {PHOTO_ROOT, VIDEO_ROOT};
        const char *rel = NULL;
        for (int k = 0; k < 2; k++) {
            size_t n = strlen(roots[k]);
            if (strncmp(emit, roots[k], n) == 0 && emit[n] == '/') rel = emit + n;
        }
        if (rel) {
            char tp[512];
            int tl = snprintf(tp, sizeof(tp), "%s%s.jpg", thumb_root, rel);
            if (tl > 0 && tl < (int)sizeof(tp)) {
                struct stat tst;
                if (stat(tp, &tst) == 0) snprintf(thumb, sizeof(thumb), "%s", tp);
            }
        }

        if (!j->first) jb_puts(j, ",");
        j->first = 0;
        jb_puts(j, "{\"t\":");
        char tc[2] = {type, '\0'};
        jb_jsonstr(j, tc);
        jb_puts(j, ",\"g\":");
        char gbuf[64];
        game_of(full, gbuf, sizeof(gbuf));
        jb_jsonstr(j, gbuf);
        jb_puts(j, ",\"name\":");
        jb_jsonstr(j, ent->d_name);
        jb_puts(j, ",\"title\":");
        char titlebuf[256];
        title_from_dat(full, titlebuf, sizeof(titlebuf));
        jb_jsonstr(j, titlebuf);
        jb_puts(j, ",\"path\":");
        jb_jsonstr(j, full + strlen(PS4_FS_PREFIX));
        jb_puts(j, ",\"thumb\":");
        jb_jsonstr(j, thumb[0] ? thumb + strlen(PS4_FS_PREFIX) : thumb);
        char num[64];
        snprintf(num, sizeof(num), ",\"size\":%lld}", (long long)st.st_size);
        jb_puts(j, num);
    }
    closedir(dp);
}

static void handle_list(int fd) {
    jsonbuf_t j = {0};
    j.first = 1;
    jb_puts(&j, "[");
    char d1[256], d2[256], t1[256], t2[256];
    snprintf(d1, sizeof(d1), PS4_FS_PREFIX "%s", PHOTO_ROOT);
    snprintf(d2, sizeof(d2), PS4_FS_PREFIX "%s", VIDEO_ROOT);
    snprintf(t1, sizeof(t1), PS4_FS_PREFIX "/user/av_contents/thumbnails/photo/NPXS20001");
    snprintf(t2, sizeof(t2), PS4_FS_PREFIX "/user/av_contents/thumbnails/video/NPXS20001");
    walk_tree(&j, d1, t1, 'p', 0);
    walk_tree(&j, d2, t2, 'v', 0);
    jb_puts(&j, "]");
    send_status(fd, 200, "OK", "application/json; charset=utf-8", (long long)j.len, NULL);
    if (j.buf) send_all(fd, j.buf, j.len);
    free(j.buf);
}

/* ---------------- media serving ---------------- */

static void serve_media(int fd, long long want_first, long long want_last, int has_range,
                        const char *query, int head_only) {
    const char *p = strstr(query, "p=");
    if (!p) { send_simple(fd, 404, "Not Found", "Not Found"); return; }
    p += 2;
    char raw[512] = {0};
    size_t i = 0;
    while (p[i] && p[i] != '&' && i + 1 < sizeof(raw)) { raw[i] = p[i]; i++; }
    char relpath[512];
    url_decode(raw, relpath, sizeof(relpath));

    if (!allowed_path(relpath)) {
        send_simple(fd, 403, "Forbidden", "Forbidden");
        return;
    }
    if (!is_media_path(relpath)) {
        send_simple(fd, 403, "Forbidden", "Forbidden");
        return;
    }

    char path[768];
    snprintf(path, sizeof(path), PS4_FS_PREFIX "%s", relpath);
    int file = open(path, O_RDONLY, 0);
    struct stat st;
    if (file < 0 || fstat(file, &st) != 0) {
        if (file >= 0) close(file);
        send_simple(fd, 404, "Not Found", "Not Found");
        return;
    }
    long long size = (long long)st.st_size;
    long long first = 0, last = size - 1;
    int partial = 0;
    if (has_range && size > 0) {
        if (want_first < 0) { /* suffix range: last N bytes */
            long long suf = -want_first;
            first = suf >= size ? 0 : size - suf;
            last = size - 1;
            partial = 1;
        } else if (want_first < size) {
            first = want_first;
            last = want_last >= first && want_last < size ? want_last : size - 1;
            partial = 1;
        }
    }
    long long length = size > 0 ? last - first + 1 : 0;

    char extra[256] = {0};
    int el = 0;
    el += snprintf(extra + el, sizeof(extra) - (size_t)el, "Accept-Ranges: bytes\r\n");
    if (partial)
        el += snprintf(extra + el, sizeof(extra) - (size_t)el,
                       "Content-Range: bytes %lld-%lld/%lld\r\n", first, last, size);
    if (strstr(query, "dl=1") != NULL) {
        const char *slash = strrchr(relpath, '/');
        el += snprintf(extra + el, sizeof(extra) - (size_t)el,
                       "Content-Disposition: attachment; filename=\"%s\"\r\n",
                       slash ? slash + 1 : relpath);
    }
    send_status(fd, partial ? 206 : 200, partial ? "Partial Content" : "OK",
                mime_for(relpath), length, extra);
    if (head_only || size <= 0) { close(file); return; }

    char *buf = malloc(65536);
    if (!buf) { close(file); return; }
    lseek(file, (off_t)first, SEEK_SET);
    long long left = length;
    while (left > 0) {
        size_t want = left < 65536 ? (size_t)left : 65536;
        ssize_t n = read(file, buf, want);
        if (n <= 0) break;
        if (send_all(fd, buf, (size_t)n) < 0) break;
        left -= n;
    }
    free(buf);
    close(file);
}

/* ---------------- request handling ---------------- */

static void handle_client(int fd) {
    char *reqbuf = malloc(16384);
    if (!reqbuf) return;
    size_t used = 0;
    /* read until end of headers (bounded) */
    while (used + 1 < 16384) {
        ssize_t n = recv(fd, reqbuf + used, 16384 - 1 - used, 0);
        if (n <= 0) { free(reqbuf); return; }
        used += (size_t)n;
        reqbuf[used] = '\0';
        if (strstr(reqbuf, "\r\n\r\n")) break;
    }
    reqbuf[used] = '\0';

    int is_head = strncmp(reqbuf, "HEAD ", 5) == 0;
    int is_get = strncmp(reqbuf, "GET ", 4) == 0;
    if (!is_get && !is_head) {
        send_simple(fd, 405, "Method Not Allowed", "Method Not Allowed");
        free(reqbuf);
        return;
    }

    /* Parse Range before tokenizing in place (strchr would stop at the NUL). */
    long long hdr_first = -1, hdr_last = -1;
    int hdr_has_range = 0;
    {
        char *n1 = strchr(reqbuf, '\n');
        if (n1) {
            /* size unknown yet: use a huge size, clamp in serve_media */
            hdr_has_range = parse_range(n1 + 1, (long long)4 * 1024 * 1024 * 1024LL,
                                        &hdr_first, &hdr_last);
        }
    }

    char *path = reqbuf + (is_head ? 5 : 4);
    char *end = strchr(path, ' ');
    if (!end) { free(reqbuf); return; }
    *end = '\0';
    char *query = strchr(path, '?');
    const char *qstr = "";
    if (query) { *query = '\0'; qstr = query + 1; }

    if (strcmp(path, "/stop") == 0) {
        /* Ask the accept loop to exit, then close the listener so accept()
         * wakes up even on platforms where shutdown is a no-op. The process
         * then returns from main and the payload loader can reap it. */
        send_simple(fd, 200, "OK", "stopping");
        free(reqbuf);
        g_stop = 1;
        if (g_listen_fd >= 0) shutdown(g_listen_fd, SHUT_RDWR);
        usleep(200000);
        return;
    }
    if (strcmp(path, "/api/list") == 0) {
        handle_list(fd);
    } else if (strcmp(path, "/media") == 0) {
        serve_media(fd, hdr_first, hdr_last, hdr_has_range, qstr, is_head);
    } else if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
        send_status(fd, 200, "OK", "text/html; charset=utf-8",
                    (long long)gallery_page_len, NULL);
        if (!is_head) send_all(fd, gallery_page, gallery_page_len);
    } else {
        send_simple(fd, 404, "Not Found", "Not Found");
    }
    free(reqbuf);
}

static void *client_thread(void *arg) {
    int fd = (int)(intptr_t)arg;
    handle_client(fd);
    close(fd);
    if (g_slots_ready) sem_post(&g_slots);
    return NULL;
}

#ifndef HOST_TEST
/* PS4 on-screen notification (same ABI as the SDK hello_world sample). */
typedef struct notify_request {
    char useless1[45];
    char message[3075];
} notify_request_t;
int sceKernelSendNotificationRequest(int, notify_request_t *, size_t, int);
#endif

#ifndef HOST_TEST
/* Best-effort LAN IPv4 for the startup notification. A UDP connect() only
 * selects the outgoing route; it sends no packets. */
static void local_ip(char *buf, size_t cap) {
    snprintf(buf, cap, "PS4-IP");
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return;
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
#ifndef __APPLE__
    dst.sin_len = sizeof(dst);
#endif
    dst.sin_family = AF_INET;
    dst.sin_port = htons(53);
    dst.sin_addr.s_addr = inet_addr("8.8.8.8");
    if (connect(fd, (struct sockaddr *)&dst, sizeof(dst)) == 0) {
        struct sockaddr_in mine;
        socklen_t len = sizeof(mine);
        memset(&mine, 0, sizeof(mine));
        if (getsockname(fd, (struct sockaddr *)&mine, &len) == 0) {
            const char *ip = inet_ntoa(mine.sin_addr);
            if (ip) snprintf(buf, cap, "%s", ip);
        }
    }
    close(fd);
}
#endif

/* Ask any already-running copy of this gallery (same port) to stop, then
 * wait until the port is free. This makes starting the payload twice —
 * e.g. again from the GoldHEN menu — a clean replacement instead of a
 * silent bind() failure in the new process. A plain TCP connect probe is
 * not enough: if something else owns the port, we must not kill it, so we
 * verify the peer speaks our tiny /stop protocol before signalling. */
static void replace_existing(void) {
    for (int attempt = 0; attempt < 3; attempt++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return;

        struct timeval tv;
        tv.tv_sec = 1; tv.tv_usec = 0;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        tv.tv_sec = 1;
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        struct sockaddr_in dst;
        memset(&dst, 0, sizeof(dst));
#ifndef __APPLE__
        dst.sin_len = sizeof(dst);
#endif
        dst.sin_family = AF_INET;
        dst.sin_addr.s_addr = inet_addr("127.0.0.1");
        dst.sin_port = htons(GALLERY_PORT);

        if (connect(fd, (struct sockaddr *)&dst, sizeof(dst)) != 0) {
            close(fd);
            return; /* nothing listening: normal first start */
        }

        const char *req = "GET /stop HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
        (void)send_all(fd, req, strlen(req));

        /* The reply is sent as headers + body in separate sends and may
         * arrive split across packets; read until the body shows up. */
        char resp[512] = {0};
        size_t used = 0;
        ssize_t n = 0;
        while (used + 1 < sizeof(resp)) {
            n = recv(fd, resp + used, sizeof(resp) - 1 - used, 0);
            if (n <= 0) break;
            used += (size_t)n;
            resp[used] = '\0';
            if (strstr(resp, "stopping") != NULL) break;
        }
        close(fd);
        n = (ssize_t)used;
        if (n <= 0 || strstr(resp, "200") == NULL || strstr(resp, "stopping") == NULL) {
            return; /* port is owned by something else; leave it alone */
        }

        /* Old copy accepted the stop request: wait for it to release the port. */
        for (int i = 0; i < 40; i++) {
            usleep(100000);
            int probe = socket(AF_INET, SOCK_STREAM, 0);
            if (probe < 0) return;
            struct timeval ptv;
            ptv.tv_sec = 0; ptv.tv_usec = 200000;
            setsockopt(probe, SOL_SOCKET, SO_SNDTIMEO, &ptv, sizeof(ptv));
            int rc = connect(probe, (struct sockaddr *)&dst, sizeof(dst));
            close(probe);
            if (rc != 0) break;
        }
        return;
    }
    /* three stop attempts failed; let bind() report the conflict */
}

static void notify_started(void) {
#ifdef HOST_TEST
    (void)0;
#else
    char ip[64];
    local_ip(ip, sizeof(ip));

    static notify_request_t req;
    memset(&req, 0, sizeof(req));
    snprintf(req.message, sizeof(req.message),
             "Gallery started: http://%s:%d/", ip, GALLERY_PORT);
    (void)sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
#endif
}

int main(void) {
    /* Browsers abort in-flight media requests (filter re-renders, closing
     * the lightbox). Without this, the first send() to a dead socket raises
     * SIGPIPE and kills the whole payload process. */
    signal(SIGPIPE, SIG_IGN);
    if (sem_init(&g_slots, 0, 8) == 0) g_slots_ready = 1;

    /* Second launch replaces the first instead of dying on bind(). */
    replace_existing();

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) return 1;
    int opt = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
#ifndef __APPLE__
    addr.sin_len = sizeof(addr);
#endif
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(GALLERY_PORT);

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(srv);
        return 1;
    }
    if (listen(srv, 16) < 0) {
        close(srv);
        return 1;
    }
    g_listen_fd = srv;
    notify_started();

    while (!g_stop) {
        /* Poll with select() so a /stop request reliably wakes the loop:
         * shutdown() on a listening socket does not wake a blocked
         * accept() on every platform. */
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(srv, &rf);
        struct timeval sel_tv;
        sel_tv.tv_sec = 0;
        sel_tv.tv_usec = 250000;
        int sr = select(srv + 1, &rf, NULL, NULL, &sel_tv);
        if (sr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (sr == 0 || !FD_ISSET(srv, &rf)) continue;

        int c = accept(srv, NULL, NULL);
        if (c < 0) {
            if (g_stop) break;
            continue;
        }
        struct timeval tv;
        tv.tv_sec = 10; tv.tv_usec = 0;
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        tv.tv_sec = 120;
        setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        if (g_slots_ready) sem_wait(&g_slots);

        pthread_t th;
        pthread_attr_t attr;
        int started = 0;
        if (pthread_attr_init(&attr) == 0) {
            pthread_attr_setstacksize(&attr, 1024 * 1024);
            if (pthread_create(&th, &attr, client_thread, (void *)(intptr_t)c) == 0) {
                pthread_detach(th);
                started = 1;
            }
            pthread_attr_destroy(&attr);
        }
        if (!started) {
            handle_client(c);
            close(c);
            if (g_slots_ready) sem_post(&g_slots);
        }
    }

    close(srv);
    g_listen_fd = -1;
    return 0;
}
