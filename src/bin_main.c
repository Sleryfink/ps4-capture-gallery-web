/*
 * PS4 Capture Gallery Web — freestanding flat binary build.
 *
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * Same gallery server as src/main.c, but built as a flat position-
 * independent .bin for direct delivery through GoldHEN's BinLoader
 * (port 9090). The SDK PIE ELF build dies on firmware 14.02 when it is
 * injected into a system process: its crt1 _start returns before main.
 * This build has no crt1, no libc and no dynamic loader — a naked
 * _start aligns the stack and calls _start_c, and every operation is a
 * raw kernel syscall. One thread serves requests by fork()ing a child
 * per client (double-fork, so no zombies).
 *
 * No pointer tables and no absolute addresses anywhere: the image is
 * loaded at an arbitrary base, so all globals are reached RIP-relative
 * and all strings are literals compared at the use site.
 *
 * Serves the same routes as the ELF build:
 *   GET  /                gallery page (embedded, see gallery_page.h)
 *   GET  /api/list        JSON list of captures (photo + video + thumbs)
 *   GET  /media?p=<path>  file bytes with HTTP Range (video playback/seek)
 *   HEAD /media?p=<path>  headers only
 *   GET  /stop            stop the server (used by the installer)
 *
 * Access is restricted to an explicit whitelist of directories under
 * /user/av_contents/. No writes (except appends to our own log file on
 * /data), no directory traversal, GET/HEAD only.
 * -DGALLERY_PORT overrides the listen port (default 8880).
 */

#include <stdarg.h>
#include <stdint.h>
#include <stddef.h>

#include "gallery_page.h"

#ifndef GALLERY_PORT
#define GALLERY_PORT 8880
#endif
#ifndef GALLERY_VERSION
#define GALLERY_VERSION "1.0.0"
#endif
__attribute__((used)) static const char gallery_version_tag[] =
    "PS4_GALLERY_VERSION=" GALLERY_VERSION;

#define PHOTO_ROOT  "/user/av_contents/photo/NPXS20001"
#define VIDEO_ROOT  "/user/av_contents/video/NPXS20001"
#define THUMB_PHOTO "/user/av_contents/thumbnails/photo/NPXS20001"
#define THUMB_VIDEO "/user/av_contents/thumbnails/video/NPXS20001"

/* ---------------- raw syscalls ---------------- */

/* Not inlined on purpose: the Orbis kernel zeroes the syscall argument
 * registers (r10/r8/r9) on return, so with inlining the compiler would
 * happily keep a pointer in r10 across two adjacent syscalls and write
 * through address 0 after the first one (seen as a ScePartyDaemon crash
 * right after the first setsockopt in set_timeouts). A real call makes
 * the caller reload everything each time.
 *
 * Error convention (FreeBSD/Orbis): the kernel reports errors via the
 * carry flag with the errno in rax as a POSITIVE value. Without the
 * `jnc/neg` dance below, an open() of a missing file comes back as
 * "fd 2" and every `< 0` check in this file passes wrongly (that made
 * stop_requested() fire permanently). BTAudio4's sc3/sc5 do the same
 * conversion; the "+r" constraints honestly declare r10/r8/r9 clobbered. */
__attribute__((noinline)) static long sys6(long n, long a1, long a2, long a3, long a4, long a5, long a6) {
    long ret;
    register long r10 __asm__("r10") = a4;
    register long r8 __asm__("r8") = a5;
    register long r9 __asm__("r9") = a6;
    __asm__ volatile("syscall; jnc 1f; neg %%rax; 1:"
                     : "=a"(ret), "+r"(r10), "+r"(r8), "+r"(r9)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3)
                     : "rcx", "r11", "memory");
    return ret;
}
#define SYS2_(n, a) sys6(n, a, 0, 0, 0, 0, 0)
#define SYS3_(n, a, b) sys6(n, a, b, 0, 0, 0, 0)
#define SYS4_(n, a, b, c) sys6(n, a, b, c, 0, 0, 0)
#define SYS5_(n, a, b, c, d) sys6(n, a, b, c, d, 0, 0)
#define SYS6_(n, a, b, c, d, e) sys6(n, a, b, c, d, e, 0)
#define SYS7_(n, a, b, c, d, e, f) sys6(n, a, b, c, d, e, f)
#define SYS_PICK(_1, _2, _3, _4, _5, _6, _7, NAME, ...) NAME
#define SYS(...) SYS_PICK(__VA_ARGS__, SYS7_, SYS6_, SYS5_, SYS4_, SYS3_, SYS2_)(__VA_ARGS__)

/* syscall numbers (FreeBSD/Orbis, from <sys/syscall.h>) */
#define NR_exit        1
#define NR_fork        2
#define NR_read        3
#define NR_write       4
#define NR_open        5
#define NR_close       6
#define NR_wait4       7
#define NR_unlink      10
#define NR_getpid      20
#define NR_recvmsg     27
#define NR_sendmsg     28
#define NR_recvfrom    29
#define NR_accept      30
#define NR_getsockname 32
#define NR_mmap        477
#define NR_munmap      73
#define NR_socket      97
#define NR_connect     98
#define NR_bind        104
#define NR_setsockopt  105
#define NR_listen      106
#define NR_getsockopt  118
#define NR_sendto      133
#define NR_shutdown    134
#define NR_stat        188
#define NR_fstat       189
#define NR_getdents    272
#define NR_nanosleep   240
#define NR_poll        209
#define NR_lseek       478
#define NR_sigprocmask 340
#define NR_thr_exit    431
#define NR_dlsym       591

#define AF_INET        2
#define SOCK_STREAM    1
#define SOCK_DGRAM     2
#define SOL_SOCKET     0xffff
#define SO_REUSEADDR   0x0004
#define SO_RCVTIMEO    0x1006
#define SO_SNDTIMEO    0x1005
#define SO_ACCEPTCONN  0x0002
#define SO_TYPE        0x1008
#define SHUT_RDWR      2
#define O_RDONLY       0x0000
#define O_WRONLY       0x0001
#define O_CREAT        0x0200
#define O_APPEND       0x0008
#define SEEK_SET       0
#define POLLIN         0x0001
#define POLLERR        0x0008
#define POLLHUP        0x0010
#define POLLNVAL       0x0020
#define PROT_READ      0x1
#define PROT_WRITE     0x2
#define MAP_PRIVATE    0x0002
#define MAP_ANONYMOUS  0x1000
#define SIG_BLOCK      1
#define SIGPIPE_NO     13

struct timeval_s { int64_t tv_sec; int64_t tv_usec; };
struct timespec_s { int64_t tv_sec; int64_t tv_nsec; };

/* End the payload thread without terminating the host process: this
 * code runs as a GoldHENLoader thread inside a system process, where
 * exit(1) would kill the host (and syscalls here are NR_thr_exit). */
static void sys_thr_exit(void) {
    SYS(NR_thr_exit, 0);
    __builtin_unreachable();
}

/* Exit a forked per-client child process (double-fork: the intermediate
 * child exits at once and is reaped by init, the grandchild serves the
 * request and exits this way). Only forked children may use this — the
 * accept-loop thread itself must use sys_thr_exit(). */
static void sys_exit(int code) {
    SYS(NR_exit, code);
    __builtin_unreachable();
}

static void msleep(long ms) {
    struct timespec_s ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    SYS(NR_nanosleep, (long)&ts, 0);
}

/* struct stat layout is kernel-defined; we only read two fields, by
 * fixed byte offset (SDK <sys/stat.h>: dev u32 @0, ino u32 @4,
 * mode u16 @8, nlink u16 @10, uid u32 @12, gid u32 @16, rdev u32 @20,
 * 3x timespec @24..71, size i64 @72, blocks i64 @80). */
#define STAT_MODE_OFF 8
#define STAT_SIZE_OFF 72
#define S_IFMT_MASK   0xF000
#define S_IFDIR_BIT   0x4000

static unsigned short stat_mode(const unsigned char *st) {
    unsigned short v;
    __builtin_memcpy(&v, st + STAT_MODE_OFF, 2);
    return v;
}
static int64_t stat_size(const unsigned char *st) {
    int64_t v;
    __builtin_memcpy(&v, st + STAT_SIZE_OFF, 8);
    return v;
}

/* ---------------- small libc replacements ---------------- */

size_t strlen(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}
int strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}
int strncmp(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i]) return (unsigned char)a[i] - (unsigned char)b[i];
        if (!a[i]) return 0;
    }
    return 0;
}
static int lower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
int strcasecmp(const char *a, const char *b) {
    while (*a && lower((unsigned char)*a) == lower((unsigned char)*b)) { a++; b++; }
    return lower((unsigned char)*a) - lower((unsigned char)*b);
}
int strncasecmp(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        int ca = lower((unsigned char)a[i]), cb = lower((unsigned char)b[i]);
        if (ca != cb) return ca - cb;
        if (!a[i]) return 0;
    }
    return 0;
}
const char *strchr(const char *s, int c) {
    for (;; s++) {
        if (*s == c) return s;
        if (!*s) return NULL;
    }
}
const char *strrchr(const char *s, int c) {
    const char *last = NULL;
    for (;; s++) {
        if (*s == c) last = s;
        if (!*s) return last;
    }
}
const char *strstr(const char *hay, const char *needle) {
    size_t nl = strlen(needle);
    if (!nl) return hay;
    for (const char *p = hay; *p; p++)
        if (!strncmp(p, needle, nl)) return p;
    return NULL;
}
void *memcpy(void *dst, const void *src, size_t n) {
    unsigned char *d = dst;
    const unsigned char *s = src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
    return dst;
}
void *memmove(void *dst, const void *src, size_t n) {
    unsigned char *d = dst;
    const unsigned char *s = src;
    if (d < s) { for (size_t i = 0; i < n; i++) d[i] = s[i]; }
    else { for (size_t i = n; i-- > 0; ) d[i] = s[i]; }
    return dst;
}
void *memset(void *dst, int v, size_t n) {
    unsigned char *d = dst;
    for (size_t i = 0; i < n; i++) d[i] = (unsigned char)v;
    return dst;
}
int memcmp(const void *a, const void *b, size_t n) {
    const unsigned char *x = a, *y = b;
    for (size_t i = 0; i < n; i++)
        if (x[i] != y[i]) return x[i] - y[i];
    return 0;
}

/* strtoll replacement: parse a (possibly signed) decimal prefix. */
static int64_t parse_dec(const char *s, const char **endp) {
    int neg = 0;
    int64_t v = 0;
    if (*s == '-') { neg = 1; s++; }
    else if (*s == '+') s++;
    while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); s++; }
    if (endp) *endp = s;
    return neg ? -v : v;
}

/* ---------------- minimal formatter ----------------
 * Supports %%, %c, %s, %d, %i, %u, %lld, %llu, %ld, %lu, %x, %04x
 * (optional '0' pad and numeric width). Returns chars written. */

static int fmt_u64(char *out, size_t cap, uint64_t v, int base, int width, int zeropad) {
    char tmp[24];
    int n = 0;
    if (v == 0) tmp[n++] = '0';
    while (v) {
        unsigned digit = (unsigned)(v % (uint64_t)base);
        tmp[n++] = (char)(digit < 10 ? '0' + digit : 'a' + digit - 10);
        v /= (uint64_t)base;
    }
    int pad = width > n ? width - n : 0;
    size_t w = 0;
    while (pad-- > 0 && w + 1 < cap) out[w++] = zeropad ? '0' : ' ';
    while (n > 0 && w + 1 < cap) out[w++] = tmp[--n];
    if (cap) out[w] = '\0';
    return (int)w;
}

static int gfmt(char *out, size_t cap, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    size_t w = 0;
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') {
            if (w + 1 < cap) out[w++] = *p;
            continue;
        }
        p++;
        if (!*p) break;
        if (*p == '%') {
            if (w + 1 < cap) out[w++] = '%';
            continue;
        }
        int zeropad = 0, width = 0;
        if (*p == '0') { zeropad = 1; p++; }
        while (*p >= '0' && *p <= '9') { width = width * 10 + (*p - '0'); p++; }
        int lcount = 0;
        while (*p == 'l') { lcount++; p++; }
        char numbuf[32];
        const char *str = NULL;
        int numlen = 0;
        switch (*p) {
        case 's':
            str = va_arg(ap, const char *);
            if (!str) str = "(null)";
            {
                size_t sl = strlen(str);
                size_t room = (w + 1 < cap) ? cap - 1 - w : 0;
                size_t take = sl < room ? sl : room;
                memcpy(out + w, str, take);
                w += take;
            }
            break;
        case 'c': {
            int c = va_arg(ap, int);
            if (w + 1 < cap) out[w++] = (char)c;
            break;
        }
        case 'd': case 'i': {
            int64_t v = (lcount > 0) ? va_arg(ap, int64_t) : va_arg(ap, int);
            if (v < 0) {
                if (w + 1 < cap) out[w++] = '-';
                numlen = fmt_u64(numbuf, sizeof(numbuf), (uint64_t)(-(v + 1)) + 1, 10, width, zeropad);
            } else {
                numlen = fmt_u64(numbuf, sizeof(numbuf), (uint64_t)v, 10, width, zeropad);
            }
            {
                size_t room = cap > 0 ? cap - 1 - w : 0;
                size_t take = (size_t)numlen < room ? (size_t)numlen : room;
                memcpy(out + w, numbuf, take);
                w += take;
            }
            break;
        }
        case 'u':
            numlen = fmt_u64(numbuf, sizeof(numbuf), (uint64_t)va_arg(ap, unsigned long), 10, width, zeropad);
            {
                size_t room = cap > 0 ? cap - 1 - w : 0;
                size_t take = (size_t)numlen < room ? (size_t)numlen : room;
                memcpy(out + w, numbuf, take);
                w += take;
            }
            break;
        case 'x':
            numlen = fmt_u64(numbuf, sizeof(numbuf), (uint64_t)va_arg(ap, unsigned int), 16, width, zeropad);
            {
                size_t room = cap > 0 ? cap - 1 - w : 0;
                size_t take = (size_t)numlen < room ? (size_t)numlen : room;
                memcpy(out + w, numbuf, take);
                w += take;
            }
            break;
        default:
            if (w + 1 < cap) out[w++] = *p;
            break;
        }
    }
    if (cap) out[w] = '\0';
    va_end(ap);
    return (int)w;
}

/* ---------------- syscall wrappers ---------------- */

static long sys_open(const char *path, long flags, long mode) {
    return SYS(NR_open, (long)path, flags, mode);
}
static long sys_read(long fd, void *buf, size_t len) {
    return SYS(NR_read, fd, (long)buf, (long)len);
}
static long sys_write(long fd, const void *buf, size_t len) {
    return SYS(NR_write, fd, (long)buf, (long)len);
}
static long sys_close(long fd) { return SYS(NR_close, fd); }
static long sys_send(long fd, const void *buf, size_t len) {
    return SYS(NR_sendto, fd, (long)buf, (long)len, 0, 0, 0);
}
static long sys_recv(long fd, void *buf, size_t len) {
    return SYS(NR_recvfrom, fd, (long)buf, (long)len, 0, 0, 0);
}
static long sys_stat(const char *path, unsigned char *st) {
    return SYS(NR_stat, (long)path, (long)st);
}
static long sys_fstat(long fd, unsigned char *st) {
    return SYS(NR_fstat, fd, (long)st);
}

static int send_all(long fd, const void *buf, size_t len) {
    const char *p = (const char *)buf;
    size_t sent = 0;
    while (sent < len) {
        long n = sys_send(fd, p + sent, len - sent);
        if (n <= 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

static void logmsg(const char *s) {
    long fd = sys_open("/data/ps4-gallery/payload.log",
                       O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) return;
    sys_write(fd, s, strlen(s));
    sys_write(fd, "\n", 1);
    sys_close(fd);
}

/* ---------------- path whitelist & media helpers ---------------- */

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

static int allowed_path(const char *path) {
    if (strstr(path, "..") != NULL) return 0;
    if (strchr(path, '\\') != NULL) return 0;
    if (!strncmp(path, "/user/av_contents/photo/NPXS20001/", 34)) return 1;
    if (!strncmp(path, "/user/av_contents/video/NPXS20001/", 34)) return 1;
    if (!strncmp(path, "/user/av_contents/thumbnails/photo/NPXS20001/", 45)) return 1;
    if (!strncmp(path, "/user/av_contents/thumbnails/video/NPXS20001/", 45)) return 1;
    return 0;
}

/* ---------------- HTTP helpers ---------------- */

static int send_status(long fd, int code, const char *reason, const char *ctype,
                       int64_t length, const char *extra) {
    char head[1024];
    int n = gfmt(head, sizeof(head),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %lld\r\n"
        "Cache-Control: no-store\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Connection: close\r\n"
        "%s\r\n",
        code, reason, ctype, (long long)length, extra ? extra : "");
    return send_all(fd, head, (size_t)n);
}
static int send_simple(long fd, int code, const char *reason, const char *body) {
    if (send_status(fd, code, reason, "text/plain; charset=utf-8",
                    (int64_t)strlen(body), NULL) < 0) return -1;
    return send_all(fd, body, strlen(body));
}

/* ---------------- range ---------------- */

static int parse_range(const char *req, int64_t size, int64_t *first, int64_t *last) {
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
                int64_t suffix = parse_dec(right, NULL);
                if (suffix <= 0) return 0;
                *first = -suffix;
                *last = size - 1;
                return 1;
            }
            int64_t start = parse_dec(left, NULL);
            if (start < 0 || start >= size) return 0;
            *first = start;
            *last = right[0] ? parse_dec(right, NULL) : size - 1;
            if (*last < *first) return 0;
            if (*last >= size) *last = size - 1;
            return 1;
        }
        if (!nl) break;
        line = nl + 1;
    }
    return 0;
}

/* ---------------- JSON listing ---------------- */

static unsigned char *g_jb;
static size_t g_jb_cap, g_jb_len;
static int g_jb_first;

static int jb_reserve(size_t extra) {
    if (g_jb_len + extra + 1 <= g_jb_cap) return 0;
    size_t nc = g_jb_cap ? g_jb_cap : (size_t)1024 * 1024;
    while (nc < g_jb_len + extra + 1) nc *= 2;
    if (nc > (size_t)64 * 1024 * 1024) return -1;
    unsigned char *nb = (unsigned char *)SYS(NR_mmap, 0, (long)nc,
        PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if ((long)nb < 0 && (long)nb > -4096) return -1;
    if (g_jb) {
        memcpy(nb, g_jb, g_jb_len);
        SYS(NR_munmap, (long)g_jb, (long)g_jb_cap);
    }
    g_jb = nb;
    g_jb_cap = nc;
    return 0;
}
static int jb_put(const char *s, size_t n) {
    if (jb_reserve(n) < 0) return -1;
    memcpy(g_jb + g_jb_len, s, n);
    g_jb_len += n;
    g_jb[g_jb_len] = '\0';
    return 0;
}
static int jb_puts(const char *s) { return jb_put(s, strlen(s)); }
static int jb_jsonstr(const char *s) {
    if (jb_puts("\"") < 0) return -1;
    for (const char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') {
            char esc[2] = {'\\', (char)c};
            if (jb_put(esc, 2) < 0) return -1;
        } else if (c < 0x20) {
            char tmp[8];
            int n = gfmt(tmp, sizeof(tmp), "\\u%04x", (unsigned)c);
            if (jb_put(tmp, (size_t)n) < 0) return -1;
        } else {
            if (jb_put(p, 1) < 0) return -1;
        }
    }
    return jb_puts("\"");
}

static void game_of(const char *path, char *buf, size_t cap) {
    const char *root = strstr(path, "/NPXS20001/");
    if (!root || cap < 2) { 
        buf[0] = 'o'; buf[1] = 't'; buf[2] = 'h'; buf[3] = 'e'; buf[4] = 'r'; buf[5] = '\0';
        return;
    }
    const char *g = root + strlen("/NPXS20001/");
    size_t i = 0;
    while (g[i] && g[i] != '/' && i + 1 < cap) { buf[i] = g[i]; i++; }
    buf[i] = '\0';
    if (!buf[0]) { buf[0] = 'o'; buf[1] = 't'; buf[2] = 'h'; buf[3] = 'e'; buf[4] = 'r'; buf[5] = '\0'; }
}

/* Title stored in the capture sidecar .dat at "<Title>_<timestamp>". */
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
    long fd = sys_open(dat, O_RDONLY, 0);
    if (fd < 0) return;
    char raw[1024];
    long n = sys_read(fd, raw, sizeof(raw) - 1);
    sys_close(fd);
    if (n <= 0) return;
    raw[n] = '\0';

    const char *best = NULL;
    size_t bestlen = 0;
    for (long k = 0; k < n; ) {
        unsigned char c = (unsigned char)raw[k];
        if (c >= 0x20 && c < 0x7f) {
            long st = k;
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
    if (len > 15 && title[len - 15] == '_') {
        int digits = 1;
        for (size_t k = len - 14; k < len; k++)
            if (title[k] < '0' || title[k] > '9') digits = 0;
        if (digits) { title[len - 15] = '\0'; len -= 15; }
    }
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

/* Walk one capture tree, append media entries to the JSON buffer.
 * getdents records: u32 fileno, u16 reclen, u8 type (4=dir, 8=file),
 * u8 namlen, name[] padded to 4 bytes. Depth <= 5. */
#define DT_DIR_K 4

static void walk_tree(const char *dir, const char *thumb_root, char type, int depth) {
    if (depth > 5) return;
    long fd = sys_open(dir, O_RDONLY, 0);
    if (fd < 0) return;

    unsigned char buf[8192];
    long n;
    while ((n = SYS(NR_getdents, fd, (long)buf, (long)sizeof(buf))) > 0) {
        long off = 0;
        while (off + 8 <= n) {
            unsigned short reclen;
            unsigned char dtype, namlen;
            memcpy(&reclen, buf + off + 4, 2);
            if (reclen < 8) break;
            dtype = buf[off + 6];
            namlen = buf[off + 7];
            const char *name = (const char *)(buf + off + 8);

            char full[512];
            if (name[0] != '.') {
                /* bound: namlen bytes */
                size_t dl = strlen(dir);
                if (dl + 1 + namlen < sizeof(full)) {
                    memcpy(full, dir, dl);
                    full[dl] = '/';
                    memcpy(full + dl + 1, name, namlen);
                    full[dl + 1 + namlen] = '\0';

                    int is_dir;
                    if (dtype == DT_DIR_K) is_dir = 1;
                    else if (dtype == 8) is_dir = 0;
                    else {
                        unsigned char st[256];
                        if (sys_stat(full, st) != 0) { off += reclen; continue; }
                        is_dir = (stat_mode(st) & S_IFMT_MASK) == S_IFDIR_BIT;
                        if (is_dir) {
                            walk_tree(full, thumb_root, type, depth + 1);
                            off += reclen;
                            continue;
                        }
                    }
                    if (is_dir) {
                        walk_tree(full, thumb_root, type, depth + 1);
                    } else if (is_media_path(full)) {
                        unsigned char st[256];
                        int64_t fsize;
                        if (dtype == 8) {
                            if (sys_stat(full, st) != 0) { off += reclen; continue; }
                        } else {
                            if (sys_stat(full, st) != 0) { off += reclen; continue; }
                        }
                        fsize = stat_size(st);

                        /* thumbnail: same relative path under thumbnails + ".jpg" */
                        char thumb[512] = "";
                        const char *rel = NULL;
                        if (!strncmp(full, PHOTO_ROOT, strlen(PHOTO_ROOT)) &&
                            full[strlen(PHOTO_ROOT)] == '/')
                            rel = full + strlen(PHOTO_ROOT);
                        else if (!strncmp(full, VIDEO_ROOT, strlen(VIDEO_ROOT)) &&
                                 full[strlen(VIDEO_ROOT)] == '/')
                            rel = full + strlen(VIDEO_ROOT);
                        if (rel) {
                            char tp[512];
                            int tl = gfmt(tp, sizeof(tp), "%s%s.jpg", thumb_root, rel);
                            if (tl > 0 && tl < (int)sizeof(tp)) {
                                unsigned char tst[256];
                                if (sys_stat(tp, tst) == 0)
                                    memcpy(thumb, tp, strlen(tp) + 1);
                            }
                        }

                        if (!g_jb_first) jb_puts(",");
                        g_jb_first = 0;
                        jb_puts("{\"t\":");
                        char tc[2] = {type, '\0'};
                        jb_jsonstr(tc);
                        jb_puts(",\"g\":");
                        char gbuf[64];
                        game_of(full, gbuf, sizeof(gbuf));
                        jb_jsonstr(gbuf);
                        jb_puts(",\"name\":");
                        char nm[260];
                        memcpy(nm, name, namlen);
                        nm[namlen] = '\0';
                        jb_jsonstr(nm);
                        jb_puts(",\"title\":");
                        char titlebuf[256];
                        title_from_dat(full, titlebuf, sizeof(titlebuf));
                        jb_jsonstr(titlebuf);
                        jb_puts(",\"path\":");
                        jb_jsonstr(full);
                        jb_puts(",\"thumb\":");
                        jb_jsonstr(thumb);
                        char num[64];
                        gfmt(num, sizeof(num), ",\"size\":%lld}", (long long)fsize);
                        jb_puts(num);
                    }
                }
            }
            off += reclen;
        }
    }
    sys_close(fd);
}

static void handle_list(long fd) {
    g_jb_len = 0;
    g_jb_first = 1;
    if (g_jb) g_jb[0] = '\0';
    jb_puts("[");
    walk_tree(PHOTO_ROOT, THUMB_PHOTO, 'p', 0);
    walk_tree(VIDEO_ROOT, THUMB_VIDEO, 'v', 0);
    jb_puts("]");
    send_status(fd, 200, "OK", "application/json; charset=utf-8", (int64_t)g_jb_len, NULL);
    if (g_jb) send_all(fd, g_jb, g_jb_len);
}

/* ---------------- media serving ---------------- */

static unsigned char g_stream_buf[65536];

static void serve_media(long fd, int64_t want_first, int64_t want_last, int has_range,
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

    long file = sys_open(relpath, O_RDONLY, 0);
    unsigned char st[256];
    if (file < 0 || sys_fstat(file, st) != 0) {
        if (file >= 0) sys_close(file);
        send_simple(fd, 404, "Not Found", "Not Found");
        return;
    }
    int64_t size = stat_size(st);
    int64_t first = 0, last = size - 1;
    int partial = 0;
    if (has_range && size > 0) {
        if (want_first < 0) {
            int64_t suf = -want_first;
            first = suf >= size ? 0 : size - suf;
            last = size - 1;
            partial = 1;
        } else if (want_first < size) {
            first = want_first;
            last = want_last >= first && want_last < size ? want_last : size - 1;
            partial = 1;
        }
    }
    int64_t length = size > 0 ? last - first + 1 : 0;

    char extra[256] = {0};
    int el = 0;
    el += gfmt(extra + el, sizeof(extra) - (size_t)el, "Accept-Ranges: bytes\r\n");
    if (partial)
        el += gfmt(extra + el, sizeof(extra) - (size_t)el,
                   "Content-Range: bytes %lld-%lld/%lld\r\n",
                   (long long)first, (long long)last, (long long)size);
    if (strstr(query, "dl=1") != NULL) {
        const char *slash = strrchr(relpath, '/');
        el += gfmt(extra + el, sizeof(extra) - (size_t)el,
                   "Content-Disposition: attachment; filename=\"%s\"\r\n",
                   slash ? slash + 1 : relpath);
    }
    send_status(fd, partial ? 206 : 200, partial ? "Partial Content" : "OK",
                mime_for(relpath), length, extra);
    if (head_only || size <= 0) { sys_close(file); return; }

    SYS(NR_lseek, file, (long)first, SEEK_SET);
    int64_t left = length;
    while (left > 0) {
        size_t want = left < 65536 ? (size_t)left : 65536;
        long n = sys_read(file, g_stream_buf, want);
        if (n <= 0) break;
        if (send_all(fd, g_stream_buf, (size_t)n) < 0) break;
        left -= n;
    }
    sys_close(file);
}

/* ---------------- request handling ---------------- */

static volatile int g_stop;
static long g_listen_fd = -1;
/* Stop sentinel file (the BTAudio4 pattern): the /stop handler runs in
 * a forked child and cannot reach the parent's memory, so it creates
 * this file; the accept loop polls for its existence every iteration
 * and exits when it appears. _start deletes it on every launch. */
#define STOP_PATH "/data/ps4-gallery/stop"
static int stop_requested(void) {
    if (g_stop) return 1;
    long fd = sys_open(STOP_PATH, O_RDONLY, 0);
    if (fd < 0) return 0;
    sys_close(fd);
    return 1;
}

static void handle_client(long fd) {
    char reqbuf[16384];
    size_t used = 0;
    while (used + 1 < sizeof(reqbuf)) {
        long n = sys_recv(fd, reqbuf + used, sizeof(reqbuf) - 1 - used);
        if (n <= 0) return;
        used += (size_t)n;
        reqbuf[used] = '\0';
        if (strstr(reqbuf, "\r\n\r\n")) break;
    }
    reqbuf[used] = '\0';

    int is_head = strncmp(reqbuf, "HEAD ", 5) == 0;
    int is_get = strncmp(reqbuf, "GET ", 4) == 0;
    if (!is_get && !is_head) {
        send_simple(fd, 405, "Method Not Allowed", "Method Not Allowed");
        return;
    }

    int64_t hdr_first = -1, hdr_last = -1;
    int hdr_has_range = 0;
    {
        const char *n1 = strchr(reqbuf, '\n');
        if (n1) {
            hdr_has_range = parse_range(n1 + 1, (int64_t)4 * 1024 * 1024 * 1024LL,
                                        &hdr_first, &hdr_last);
        }
    }

    char *path = reqbuf + (is_head ? 5 : 4);
    char *end = (char *)strchr(path, ' ');
    if (!end) return;
    *end = '\0';
    char *query = (char *)strchr(path, '?');
    const char *qstr = "";
    if (query) { *query = '\0'; qstr = query + 1; }

    if (strcmp(path, "/stop") == 0) {
        /* Runs in a forked child: answer, then create the stop sentinel
         * file. The parent accept loop sees it within 250 ms and exits
         * (thr_exit). A child's g_stop write would never reach the
         * parent — fork copies memory — hence the file. */
        send_simple(fd, 200, "OK", "stopping");
        g_stop = 1;
        {
            /* Best effort from this forked child (its /data writes may
             * land in a private sandbox view the parent cannot see);
             * the reliable paths are the shutdown() below and the
             * sentinel created by the new instance / installer app. */
            long sfd = sys_open(STOP_PATH, O_WRONLY | O_CREAT, 0644);
            if (sfd >= 0) {
                sys_write(sfd, "stop\n", 5);
                sys_close(sfd);
            }
        }
        if (g_listen_fd >= 0) SYS(NR_shutdown, g_listen_fd, SHUT_RDWR);
        msleep(200);
        return;
    }
    if (strcmp(path, "/api/list") == 0) {
        handle_list(fd);
    } else if (strcmp(path, "/media") == 0) {
        serve_media(fd, hdr_first, hdr_last, hdr_has_range, qstr, is_head);
    } else if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
        send_status(fd, 200, "OK", "text/html; charset=utf-8",
                    (int64_t)gallery_page_len, NULL);
        if (!is_head) send_all(fd, gallery_page, gallery_page_len);
    } else {
        send_simple(fd, 404, "Not Found", "Not Found");
    }
}

/* ---------------- startup helpers ---------------- */

struct sockaddr_in_s {
    unsigned char sin_len;
    unsigned char sin_family;
    unsigned short sin_port;
    unsigned char sin_addr[4];
    char sin_zero[8];
};

static void set_timeouts(long fd, long rcv_sec, long snd_sec) {
    struct timeval_s tv;
    tv.tv_sec = rcv_sec; tv.tv_usec = 0;
    SYS(NR_setsockopt, fd, SOL_SOCKET, SO_RCVTIMEO, (long)&tv, (long)sizeof(tv));
    tv.tv_sec = snd_sec; tv.tv_usec = 0;
    SYS(NR_setsockopt, fd, SOL_SOCKET, SO_SNDTIMEO, (long)&tv, (long)sizeof(tv));
}

/* Best-effort LAN IPv4 for the startup log line. A UDP connect() only
 * selects the outgoing route; it sends no packets. */
static void local_ip(char *buf, size_t cap) {
    buf[0] = 'P'; buf[1] = 'S'; buf[2] = '4'; buf[3] = '\0';
    long fd = SYS(NR_socket, AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return;
    struct sockaddr_in_s dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_len = sizeof(dst);
    dst.sin_family = AF_INET;
    dst.sin_port = (unsigned short)((53 & 0xff) << 8 | (53 >> 8));
    dst.sin_addr[0] = 8; dst.sin_addr[1] = 8; dst.sin_addr[2] = 8; dst.sin_addr[3] = 8;
    if (SYS(NR_connect, fd, (long)&dst, (long)sizeof(dst)) == 0) {
        struct sockaddr_in_s mine;
        unsigned int len = sizeof(mine);
        memset(&mine, 0, sizeof(mine));
        if (SYS(NR_getsockname, fd, (long)&mine, (long)&len) == 0) {
            gfmt(buf, cap, "%d.%d.%d.%d",
                 mine.sin_addr[0], mine.sin_addr[1], mine.sin_addr[2], mine.sin_addr[3]);
        }
    }
    SYS(NR_close, fd);
}

/* On-screen notification, same ABI as the SDK hello_world sample:
 * sceKernelSendNotificationRequest(0, req, sizeof(req), 0) with
 * req = { 45-byte header, 3075-byte text }. A flat image cannot link
 * SPRX symbols, so resolve the function by name via syscall 591
 * (dynlib dlsym, handle 0x2001 = RTLD_DEFAULT) — the same mechanism
 * BTAudio4's runtime.h uses. Best effort: failure is silent. */
typedef struct {
    char useless1[45];
    char message[3075];
} notify_request_t;
typedef int (*notify_fn_t)(int, notify_request_t *, unsigned long, int);

static void notify_started(const char *ip) {
    notify_fn_t send = 0;
    if (SYS(NR_dlsym, 0x2001, (long)"sceKernelSendNotificationRequest",
            (long)&send) != 0 || !send)
        return;
    static notify_request_t req;
    memset(&req, 0, sizeof(req));
    gfmt(req.message, sizeof(req.message),
         "Gallery started: http://%s:%d/", ip, GALLERY_PORT);
    (void)send(0, &req, sizeof(req), 0);
}

/* Ask any already-running copy of this gallery (same port) to stop, then
 * wait until the port is free. Verifies the peer speaks our /stop
 * protocol before signalling, so a foreign port owner is left alone. */
static void replace_existing(void) {
    for (int attempt = 0; attempt < 3; attempt++) {
        long fd = SYS(NR_socket, AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return;
        set_timeouts(fd, 1, 1);

        struct sockaddr_in_s dst;
        memset(&dst, 0, sizeof(dst));
        dst.sin_len = sizeof(dst);
        dst.sin_family = AF_INET;
        dst.sin_addr[0] = 127; dst.sin_addr[1] = 0; dst.sin_addr[2] = 0; dst.sin_addr[3] = 1;
        dst.sin_port = (unsigned short)(((GALLERY_PORT) & 0xff) << 8 |
                                        (((GALLERY_PORT) >> 8) & 0xff));

        if (SYS(NR_connect, fd, (long)&dst, (long)sizeof(dst)) != 0) {
            sys_close(fd);
            return;
        }

        const char *req = "GET /stop HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
        (void)send_all(fd, req, strlen(req));

        char resp[512] = {0};
        size_t used = 0;
        while (used + 1 < sizeof(resp)) {
            long n = sys_recv(fd, resp + used, sizeof(resp) - 1 - used);
            if (n <= 0) break;
            used += (size_t)n;
            resp[used] = '\0';
            if (strstr(resp, "stopping") != NULL) break;
        }
        sys_close(fd);
        if (used == 0 || strstr(resp, "200") == NULL || strstr(resp, "stopping") == NULL) {
            return;
        }

        /* The peer confirmed our /stop protocol. Its handler runs in a
         * forked child whose /data writes the parent may never see, so
         * create the stop sentinel ourselves (this thread CAN write —
         * payload.log proves it) before waiting for the port to free.
         * _start unlinks the sentinel again before serving. */
        {
            long sfd = sys_open(STOP_PATH, O_WRONLY | O_CREAT, 0644);
            if (sfd >= 0) {
                sys_write(sfd, "stop\n", 5);
                sys_close(sfd);
            }
        }

        for (int i = 0; i < 40; i++) {
            msleep(100);
            long probe = SYS(NR_socket, AF_INET, SOCK_STREAM, 0);
            if (probe < 0) return;
            set_timeouts(probe, 0, 0);
            /* 0 timeouts = non-blocking-ish probe window; connect fails fast */
            long rc = SYS(NR_connect, probe, (long)&dst, (long)sizeof(dst));
            sys_close(probe);
            if (rc != 0) break;
        }
        return;
    }
}

/* Block SIGPIPE process-wide so a dead browser connection only makes
 * send() fail with EPIPE instead of killing the server. */
static void block_sigpipe(void) {
    unsigned char mask[128];
    memset(mask, 0, sizeof(mask));
    mask[SIGPIPE_NO / 8] |= (unsigned char)(1u << (SIGPIPE_NO % 8));
    SYS(NR_sigprocmask, SIG_BLOCK, (long)mask, 0);
}

/* ---------------- listener (rest-mode resilient) ----------------
 * Rest mode suspends the payload process on this kernel: the process
 * and its fds survive the wake, but the network stack reclaims the
 * listening socket — accept() then fails forever (documented by the
 * rest-mode-resilient servers zftpd and remote-download-manager, and
 * reproduced here: port open, loop alive, nothing served). The loop
 * therefore probes the listener and recreates it with backoff
 * instead of dying: create -> bind -> listen, retrying until the
 * network is back or a stop is requested. */

static long make_listener(void) {
    long srv = SYS(NR_socket, AF_INET, SOCK_STREAM, 0);
    if (srv < 0) return -1;
    int opt = 1;
    SYS(NR_setsockopt, srv, SOL_SOCKET, SO_REUSEADDR, (long)&opt, (long)sizeof(opt));

    struct sockaddr_in_s addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_len = sizeof(addr);
    addr.sin_family = AF_INET;
    addr.sin_addr[0] = 0; addr.sin_addr[1] = 0; addr.sin_addr[2] = 0; addr.sin_addr[3] = 0;
    addr.sin_port = (unsigned short)(((GALLERY_PORT) & 0xff) << 8 |
                                     (((GALLERY_PORT) >> 8) & 0xff));

    if (SYS(NR_bind, srv, (long)&addr, (long)sizeof(addr)) < 0 ||
        SYS(NR_listen, srv, 16) < 0) {
        sys_close(srv);
        return -1;
    }
    return srv;
}

/* Is this fd still a live listening socket? (zftpd-style liveness
 * probe: SO_TYPE must read SOCK_STREAM and SO_ACCEPTCONN must say
 * listen() happened. A rest-mode-reclaimed fd fails one of these,
 * or getsockopt itself errors.) */
static int listener_alive(long fd) {
    int type = 0, acc = 0;
    unsigned int len = sizeof(type);
    if (SYS(NR_getsockopt, fd, SOL_SOCKET, SO_TYPE, (long)&type, (long)&len) < 0)
        return 0;
    len = sizeof(acc);
    if (SYS(NR_getsockopt, fd, SOL_SOCKET, SO_ACCEPTCONN, (long)&acc, (long)&len) < 0)
        return 0;
    /* SO_ACCEPTCONN is only documented as boolean; this kernel
     * returns 2 for a listening socket (1 was falsely "dead").
     * Any nonzero value means listen() happened — alive. */
    return type == SOCK_STREAM && acc != 0;
}

/* Close the dead listener and recreate it, backing off 500ms -> 10s
 * while the network is still down (same schedule zftpd uses).
 * Returns the new fd, or -1 when stop was requested meanwhile. */
static long recreate_listener(long old) {
    if (old >= 0) sys_close(old);
    long backoff = 500;
    for (;;) {
        if (stop_requested()) return -1;
        long srv = make_listener();
        if (srv >= 0) return srv;
        msleep(backoff);
        if (backoff < 10000) backoff *= 2;
    }
}

/* ---------------- entry ---------------- */

__attribute__((used)) static void _start_c(void) {
    block_sigpipe();
    logmsg("bin gallery: _start");

    replace_existing();

    /* Clear any stale stop sentinel from a previous run. */
    SYS(NR_unlink, (long)STOP_PATH);

    long srv = make_listener();
    if (srv < 0) { logmsg("listener create failed"); sys_thr_exit(); }
    g_listen_fd = srv;

    {
        char ip[64];
        char line[128];
        local_ip(ip, sizeof(ip));
        gfmt(line, sizeof(line), "bin gallery: http://%s:%d/ (v%s)", ip, GALLERY_PORT, GALLERY_VERSION);
        logmsg(line);
        notify_started(ip);
    }


    /* Blocking accept loop woken by poll() with a 250 ms timeout: every
     * iteration re-checks the stop sentinel file (created by the /stop
     * handler in a forked child) — the reliable shutdown path on this
     * kernel, since shutdown() on the listen socket does not wake
     * poll() and a child's in-memory flag never reaches the parent.
     *
     * Rest mode kills the listening socket while this process sleeps:
     * afterwards poll/accept keep failing on the dead fd (or poll
     * silently times out because the reclaimed socket never fires).
     * Counting consecutive failures — and probing liveness while
     * idle — lets the loop recreate the listener with backoff and
     * resume serving on its own (see recreate_listener). */
    int fails = 0;
    long idle_probes = 0;
    while (!stop_requested()) {
        struct { int fd; short events; short revents; } pfd;
        pfd.fd = (int)srv;
        pfd.events = POLLIN;
        pfd.revents = 0;
        long sr = SYS(NR_poll, (long)&pfd, 1, 250);
        if (sr < 0) {
            if (stop_requested()) break;
            fails++;
            if (fails < 20) continue;
            /* fall through to listener recreate below */
        } else if (sr == 0) {
            fails = 0;
            /* Idle health: a reclaimed listener may just never fire.
             * Probe it every ~5 s of silence and recreate if dead. */
            if (++idle_probes >= 20) {
                idle_probes = 0;
                if (!listener_alive(srv)) {
                    logmsg("listener dead while idle (rest mode?) — recreating");
                    long ns = recreate_listener(srv);
                    if (ns < 0) break;
                    srv = ns;
                    g_listen_fd = srv;
                    char ip2[64];
                    local_ip(ip2, sizeof(ip2));
                    char line2[128];
                    gfmt(line2, sizeof(line2), "bin gallery: resumed http://%s:%d/", ip2, GALLERY_PORT);
                    logmsg(line2);
                    notify_started(ip2);
                }
            }
            continue;
        } else if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            if (stop_requested()) break;
            fails++;
            if (fails < 20) { msleep(50); continue; }
            /* fall through to listener recreate below */
        } else if (!(pfd.revents & POLLIN)) {
            continue;
        }

        if (fails >= 20) {
            logmsg("listener failing repeatedly — recreating");
            long ns = recreate_listener(srv);
            if (ns < 0) break;
            srv = ns;
            g_listen_fd = srv;
            fails = 0;
            idle_probes = 0;
            char ip2[64];
            local_ip(ip2, sizeof(ip2));
            char line2[128];
            gfmt(line2, sizeof(line2), "bin gallery: resumed http://%s:%d/", ip2, GALLERY_PORT);
            logmsg(line2);
            notify_started(ip2);
            continue;
        }

        long c = SYS(NR_accept, srv, 0, 0);
        if (c < 0) {
            if (stop_requested()) break;
            /* Dead listener (rest mode) or transient: count it (the
             * recreate threshold above catches a persistent run) and
             * avoid busy-spinning. */
            fails++;
            msleep(50);
            continue;
        }
        fails = 0;
        set_timeouts(c, 10, 120);

        /* One forked child per client (double-fork: the intermediate
         * child exits at once, so nobody has to reap zombies). If fork
         * is unavailable, handle the request inline. */
        long pid = SYS(NR_fork, 0);
        if (pid == 0) {
            long pid2 = SYS(NR_fork, 0);
            if (pid2 == 0) {
                /* Keep the inherited listen fd open and g_listen_fd
                 * valid: the /stop handler shutdown()s it, which is
                 * what wakes the parent's poll with POLLERR/POLLHUP.
                 * (Closing it here first would make that a no-op.)
                 * The process exits right after, closing everything. */
                handle_client(c);
                sys_close(c);
                sys_exit(0);
            }
            sys_exit(0);
        } else if (pid > 0) {
            sys_close(c);
            continue;
        }
        handle_client(c);
        sys_close(c);
    }

    sys_close(srv);
    g_listen_fd = -1;
    logmsg("bin gallery: stopped");
    sys_thr_exit();
}

__attribute__((naked)) void _start(void) {
    /* GoldHEN's BIN loader validates the image start: the classic
     * function prologue (push %rbp; mov %rsp,%rbp) must be first. */
    __asm__ volatile(
        "pushq %%rbp\n\t"
        "movq %%rsp, %%rbp\n\t"
        "and $-16, %%rsp\n\t"
        "call _start_c\n\t"
        "mov $1, %%eax\n\t"
        "xor %%edi, %%edi\n\t"
        "syscall\n\t"
        ::: "memory");
}
