/*
 * PS4 Capture Gallery Web — simple PKG updater app.
 *
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * On launch this app checks the newest bin-v* GitHub release and
 * brings /data/payloads/ps4-gallery.bin up to date:
 *   - missing payload, or installed SHA-256 different from the newest
 *     known build: install that build, verify SHA-256, atomically
 *     replace it, stop a running gallery (HTTP /stop + stop sentinel
 *     file) and start the new build through BinLoader loopback
 *   - up to date but not running: also start it (one BinLoader send)
 * "Newest known build" is the GitHub release when online; offline it
 * is the copy built into this PKG (/app0/ps4-gallery.bin, see
 * pkg/Makefile), so the first Install never needs internet.
 *   - menu chain (two word buttons per dialog; the firmware follows
 *     the system button assignment via ATTRIBUTE=0x20):
 *     missing/outdated -> Install|Update / Exit; up to date -> OK / Delete;
 *     Delete -> Cancel / Delete; no target build -> Retry / Delete
 *
 * Release check uses the GitHub API asset URLs first (small redirect
 * headers) and falls back to the direct download URL for the found tag.
 * Up-to-date == installed hash equals the target build's hash
 * (SHA256SUMS.txt online, built-in copy's hash offline).
 * Delete stops the gallery (HTTP /stop + stop sentinel) and unlinks the .bin;
 * this app itself stays installed. Every step is logged to
 * /data/ps4-gallery/launcher.log and failures are shown in dialog text.
 */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <orbis/CommonDialog.h>
#include <orbis/Http.h>
#include <orbis/MsgDialog.h>
#include <orbis/Net.h>
#include <orbis/Ssl.h>
#include <orbis/Sysmodule.h>
#include <orbis/SystemService.h>

#ifndef APP_VERSION
#define APP_VERSION "2.7.0"
#endif

#define REPO_URL     "https://github.com/Sleryfink/ps4-capture-gallery-web"
/* Payload releases are tagged bin-vX.Y.Z (the installer PKG lives under
 * pkg-vX.Y.Z). The app lists releases and picks the newest bin-* one,
 * so a PKG release can never be mistaken for the payload release and
 * old bin releases stay available. Fallbacks build the download URL
 * from the tag that was actually found (g_elf_tag), never a fixed tag.
 * (Payload was an SDK PIE ELF before v1.1.0; that build no longer
 * launches through BinLoader on firmware 14.02, hence the .bin.) */
#define API_LIST_URL "https://api.github.com/repos/Sleryfink/ps4-capture-gallery-web/releases?per_page=100"
#define DOWNLOAD_URL_FMT REPO_URL "/releases/download/%s"
#define ELF_NAME     "ps4-gallery.bin"
#define SUMS_NAME    "SHA256SUMS.txt"

#define DATA_DIR      "/data/ps4-gallery"
#define LOG_PATH      DATA_DIR "/launcher.log"
#define TMP_ELF       DATA_DIR "/ps4-gallery.bin.tmp"
#define PAYLOAD_PATH  "/data/payloads/" ELF_NAME
#define STOP_PATH     DATA_DIR "/stop"
#define EMBEDDED_PATH "/app0/" ELF_NAME
#define AUTORUN_INI   "/data/GoldHEN/payloads.ini"
#define AUTORUN_LINE  "/user/data/payloads/" ELF_NAME " = 1"
#define VERSION_TAG   "PS4_GALLERY_VERSION="
#define GALLERY_PORT  8880
#define BINLOADER_PORT 9090

/* ---------------------------------------------------------------- helpers */

static char *xstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

static char *strfmt(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    return xstrdup(buf);
}

static void logf_(const char *fmt, ...) {
    char line[1024], ts[32];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    time_t now = time(NULL);
    strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", localtime(&now));
    FILE *f = fopen(LOG_PATH, "a");
    if (!f) return;
    fprintf(f, "%s %s\n", ts, line);
    fclose(f);
}

/* Whole file in memory; sandbox stat() sizes are unreliable. */
static unsigned char *slurp(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    unsigned char *buf = NULL;
    size_t cap = 0, n = 0, r;
    if (!f) return NULL;
    do {
        if (n == cap) {
            unsigned char *nb = realloc(buf, cap = cap ? cap * 2 : 64 * 1024);
            if (!nb) { free(buf); fclose(f); return NULL; }
            buf = nb;
        }
        r = fread(buf + n, 1, cap - n, f);
        n += r;
    } while (r > 0);
    fclose(f);
    *len = n;
    return buf;
}

static int file_exists(const char *path) {
    FILE *f = fopen(path, "rb");
    if (f) { fclose(f); return 1; }
    return 0;
}

static int write_file_atomic(const char *path, const void *data, size_t len) {
    char *tmp = strfmt("%s.tmp", path);
    if (!tmp) return 0;
    FILE *f = fopen(tmp, "wb");
    int ok = f && fwrite(data, 1, len, f) == len;
    if (f && fclose(f) != 0) ok = 0;
    ok = ok && rename(tmp, path) == 0;
    free(tmp);
    return ok;
}

/* Version tag inside the payload .bin ("PS4_GALLERY_VERSION=1.2.3"), for
 * display only. Returns 1 when a non-empty tag was found. Payloads built
 * before the tag existed simply yield "" — update detection uses hashes. */
static int payload_version_of(const char *path, char *out, size_t n) {
    size_t len = 0, tl = strlen(VERSION_TAG), j = 0;
    unsigned char *buf = slurp(path, &len);
    out[0] = 0;
    if (!buf) return 0;
    for (size_t i = 0; i + tl <= len; i++) {
        if (memcmp(buf + i, VERSION_TAG, tl) != 0) continue;
        const unsigned char *v = buf + i + tl;
        while (v < buf + len && *v >= 0x20 && *v < 0x7f && j + 1 < n) out[j++] = (char)*v++;
        out[j] = 0;
        free(buf);
        return j > 0;
    }
    free(buf);
    return 0;
}

/* ---------------------------------------------------------------- SHA-256 */

typedef struct { uint32_t h[8]; uint64_t len; unsigned char buf[64]; size_t buflen; } sha256_ctx;

static const uint32_t SHA256_K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(sha256_ctx *c, const unsigned char *p) {
    uint32_t w[64], a, b, cc, d, e, f, g, h;
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
               ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = c->h[0]; b = c->h[1]; cc = c->h[2]; d = c->h[3];
    e = c->h[4]; f = c->h[5]; g = c->h[6]; h = c->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + S1 + ch + SHA256_K[i] + w[i];
        uint32_t S0 = ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22);
        uint32_t mj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = S0 + mj;
        h = g; g = f; f = e; e = d + t1; d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

static void sha256_init(sha256_ctx *c) {
    static const uint32_t h0[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
    memcpy(c->h, h0, sizeof h0);
    c->len = 0;
    c->buflen = 0;
}

static void sha256_update_raw(sha256_ctx *c, const unsigned char *data, size_t len) {
    while (len > 0) {
        size_t take = 64 - c->buflen;
        if (take > len) take = len;
        memcpy(c->buf + c->buflen, data, take);
        c->buflen += take;
        data += take;
        len -= take;
        if (c->buflen == 64) {
            sha256_block(c, c->buf);
            c->buflen = 0;
        }
    }
}

static void sha256_update(sha256_ctx *c, const unsigned char *data, size_t len) {
    c->len += len;
    sha256_update_raw(c, data, len);
}

static void sha256_final(sha256_ctx *c, unsigned char out[32]) {
    uint64_t bits = c->len * 8;
    unsigned char pad = 0x80, zero = 0;
    sha256_update_raw(c, &pad, 1);
    while (c->buflen != 56) sha256_update_raw(c, &zero, 1);
    unsigned char lenbuf[8];
    for (int i = 0; i < 8; i++) lenbuf[i] = (unsigned char)(bits >> (56 - i * 8));
    memcpy(c->buf + c->buflen, lenbuf, 8);
    sha256_block(c, c->buf);
    for (int i = 0; i < 8; i++) {
        out[i * 4] = (unsigned char)(c->h[i] >> 24);
        out[i * 4 + 1] = (unsigned char)(c->h[i] >> 16);
        out[i * 4 + 2] = (unsigned char)(c->h[i] >> 8);
        out[i * 4 + 3] = (unsigned char)c->h[i];
    }
}

/* SHA-256 hex of a whole file, or 0 when it cannot be read. */
static int sha256_file_hex(const char *path, char out[65]) {
    static unsigned char buf[64 * 1024];
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    sha256_ctx c;
    sha256_init(&c);
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) sha256_update(&c, buf, n);
    fclose(f);
    unsigned char dig[32];
    sha256_final(&c, dig);
    static const char hexd[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out[i * 2] = hexd[dig[i] >> 4];
        out[i * 2 + 1] = hexd[dig[i] & 15];
    }
    out[64] = 0;
    return 1;
}

/* Expected hash for ps4-gallery.elf from SHA256SUMS.txt content. */
static int parse_expected_hash(char *sums, char out[65]) {
    char *save = NULL;
    for (char *line = strtok_r(sums, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char hash[80] = "", name[256] = "";
        if (sscanf(line, "%79s %255s", hash, name) != 2) continue;
        const char *base = strrchr(name, '/');
        base = base ? base + 1 : name;
        if (*base == '*') base++;
        if (!strcmp(base, ELF_NAME)) {
            snprintf(out, 65, "%s", hash);
            for (char *p = out; *p; p++)
                if (*p >= 'A' && *p <= 'F') *p += 32;
            return 1;
        }
    }
    return 0;
}

/* ----------------------------------------------------------------- HTTP */

static int g_http_ready = 0;
static int g_net_mem = 0, g_http_ctx = 0, g_ssl_ctx = 0;

static int ssl_accept_any(int32_t id, unsigned int err, void *const cert[], int num, void *arg) {
    (void)id; (void)err; (void)cert; (void)num; (void)arg;
    return 1; /* the payload itself is verified by SHA-256 afterwards */
}

static int http_init(void) {
    if (g_http_ready) return 1;
    if (sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_NET) < 0) return 0;
    if (sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_HTTP) < 0) return 0;
    if (sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_SSL) < 0) return 0;
    if (sceNetInit() < 0) return 0;
    g_net_mem = sceNetPoolCreate("netPool", 64 * 1024, 0);
    if (g_net_mem < 0) return 0;
    g_ssl_ctx = sceSslInit(SSL_POOLSIZE);
    if (g_ssl_ctx < 0) return 0;
    g_http_ctx = sceHttpInit(g_net_mem, g_ssl_ctx, LIBHTTP_POOLSIZE);
    if (g_http_ctx < 0) return 0;
    g_http_ready = 1;
    return 1;
}

static const char *find_header_value(const char *headers, const char *name) {
    size_t nl = strlen(name);
    const char *p = headers;
    while (*p) {
        if (strncasecmp(p, name, nl) == 0 && p[nl] == ':') {
            p += nl + 1;
            while (*p == ' ' || *p == '\t') p++;
            return p;
        }
        const char *eol = strchr(p, '\n');
        if (!eol) break;
        p = eol + 1;
    }
    return NULL;
}

/* One GET attempt. The template auto-follows redirects (GitHub release
 * assets 302 to a CDN); a leftover 3xx still reports its Location
 * through `redirect` for manual following by http_fetch.
 * Body goes to dst_path, or to *dst_mem, or is discarded. */
static int http_get_once(const char *url, const char *dst_path, char **dst_mem,
                         const char *accept, char *redirect, size_t redirect_cap) {
    int tpl = 0, conn = 0, req = 0, ok = 0;
    FILE *f = NULL;
    char *mem = NULL;
    size_t mem_len = 0, mem_cap = 0;
    redirect[0] = 0;

    tpl = sceHttpCreateTemplate(g_http_ctx, "Mozilla/5.0 (PlayStation 4)", ORBIS_HTTP_VERSION_1_1, 1);
    if (tpl < 0) { logf_("http template: 0x%08x", tpl); return 0; }
    /* github.com's release redirect carries ~5.6 KB of headers (4 KB CSP);
     * the default header limit is 5000 bytes. 0x2000 on the template is
     * the proven value used by elfldr/elf-arsenal. */
    sceHttpSetResponseHeaderMaxSize(tpl, 0x2000);
    sceHttpSetAutoRedirect(tpl, 1);
    sceHttpSetResolveTimeOut(tpl, 15u * 1000000u);
    sceHttpSetConnectTimeOut(tpl, 30u * 1000000u);
    sceHttpSetSendTimeOut(tpl, 30u * 1000000u);
    sceHttpSetRecvTimeOut(tpl, 60u * 1000000u);
    sceHttpsSetSslCallback(tpl, ssl_accept_any, NULL);
    conn = sceHttpCreateConnectionWithURL(tpl, url, 0);
    if (conn < 0) { logf_("http connect %s: 0x%08x", url, conn); goto done; }
    req = sceHttpCreateRequestWithURL(conn, ORBIS_METHOD_GET, url, 0);
    if (req < 0) { logf_("http request: 0x%08x", req); goto done; }
    if (accept) {
        int32_t arc = sceHttpAddRequestHeader(req, "Accept", accept, 0);
        logf_("Accept header on request: 0x%08x", (unsigned)arc);
    }
    if (sceHttpSendRequest(req, NULL, 0) < 0) {
        logf_("http send %s failed", url);
        goto done;
    }
    int32_t status = 0;
    if (sceHttpGetStatusCode(req, &status) < 0) {
        logf_("http status read failed for %s", url);
        goto done;
    }
    if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
        char *headers = NULL;
        size_t hsize = 0;
        if (sceHttpGetAllResponseHeaders(req, &headers, &hsize) == 0 && headers) {
            const char *loc = find_header_value(headers, "Location");
            if (loc) snprintf(redirect, redirect_cap, "%.*s", (int)strcspn(loc, "\r\n"), loc);
        }
        logf_("http %d for %s -> %.100s", (int)status, url, redirect);
        goto done;
    }
    if (status != 200) {
        logf_("http status %d for %s", (int)status, url);
        goto done;
    }
    if (dst_path) {
        f = fopen(dst_path, "wb");
        if (!f) { logf_("cannot create %s", dst_path); goto done; }
    }
    for (;;) {
        static unsigned char buf[32 * 1024];
        int n = sceHttpReadData(req, buf, sizeof buf);
        if (n < 0) break;
        if (n == 0) { ok = 1; break; }
        if (f) {
            if ((int)fwrite(buf, 1, (size_t)n, f) != n) break;
        } else if (dst_mem) {
            if (mem_len + (size_t)n + 1 > mem_cap) {
                size_t nc = (mem_len + (size_t)n + 1) * 2 + 4096;
                char *nb = realloc(mem, nc);
                if (!nb) break;
                mem = nb;
                mem_cap = nc;
            }
            memcpy(mem + mem_len, buf, (size_t)n);
            mem_len += (size_t)n;
        }
    }
done:
    if (f) fclose(f);
    if (req > 0) sceHttpDeleteRequest(req);
    if (conn > 0) sceHttpDeleteConnection(conn);
    if (tpl > 0) sceHttpDeleteTemplate(tpl);
    if (ok && dst_mem) {
        mem = realloc(mem, mem_len + 1);
        mem[mem_len] = 0;
        *dst_mem = mem;
    } else {
        free(mem);
    }
    return ok;
}

/* GET to file/memory, manually following any leftover redirects.
 * `accept`, when set, is sent only on the first (API) hop. */
static int http_fetch(const char *url, const char *dst_path, char **dst_mem,
                      const char *accept) {
    if (!http_init()) { logf_("http init failed"); return 0; }
    char current[2048];
    snprintf(current, sizeof current, "%s", url);
    for (int hop = 0; hop < 6; hop++) {
        char redirect[2048];
        if (http_get_once(current, dst_path, dst_mem, hop == 0 ? accept : NULL,
                          redirect, sizeof redirect)) return 1;
        if (!redirect[0]) return 0;
        if (strncmp(redirect, "http://", 7) == 0 || strncmp(redirect, "https://", 8) == 0) {
            snprintf(current, sizeof current, "%s", redirect);
        } else {
            const char *scheme = strstr(current, "://");
            const char *host = scheme ? scheme + 3 : current;
            const char *slash = strchr(host, '/');
            size_t prefix = slash ? (size_t)(slash - current) : strlen(current);
            if (prefix + strlen(redirect) + 1 >= sizeof current) return 0;
            char next[2048];
            snprintf(next, sizeof next, "%.*s%s", (int)prefix, current, redirect);
            snprintf(current, sizeof current, "%s", next);
        }
    }
    logf_("too many redirects for %s", url);
    return 0;
}

static int download_file(const char *url, const char *path) {
    return http_fetch(url, path, NULL, NULL);
}

/* Download via a GitHub API asset URL: needs
 * Accept: application/octet-stream, whose redirect headers stay small. */
static int download_file_api(const char *url, const char *path) {
    return http_fetch(url, path, NULL, "application/octet-stream");
}

static int download_mem(const char *url, char **out) {
    return http_fetch(url, NULL, out, NULL);
}

static int download_mem_accept(const char *url, char **out, const char *accept) {
    return http_fetch(url, NULL, out, accept);
}

static int download_mem_api(const char *url, char **out) {
    return http_fetch(url, NULL, out, "application/octet-stream");
}

/* API asset URLs from the release JSON; empty when unavailable. */
static char g_api_elf_url[2048] = "";
static char g_api_sums_url[2048] = "";
/* Full tag of the release chosen from the list, e.g. "bin-v1.1.0";
 * used only to build direct download fallback URLs. */
static char g_elf_tag[128] = "";

/* First simple JSON string value for `key`, e.g. "tag_name": "v1.2.3". */
static int json_value_string(const char *json, const char *key, char *out, size_t cap) {
    char pat[128];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(json, pat);
    out[0] = 0;
    if (!p) return 0;
    p = strchr(p + strlen(pat), ':');
    if (!p) return 0;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '"') return 0;
    p++;
    snprintf(out, cap, "%.*s", (int)strcspn(p, "\"\r\n"), p);
    return out[0] != 0;
}

/* Finds the api.github.com asset URL for `asset_name`: the "url" field
 * right before that asset's "name" field in the release JSON. */
static int find_asset_url(const char *json, const char *asset_name, char *out, size_t cap) {
    out[0] = 0;
    char pat1[192], pat2[192];
    snprintf(pat1, sizeof pat1, "\"name\": \"%s\"", asset_name);
    snprintf(pat2, sizeof pat2, "\"name\":\"%s\"", asset_name);
    const char *namepos = strstr(json, pat1);
    if (!namepos) namepos = strstr(json, pat2);
    if (!namepos) return 0;
    const char *urlpos = NULL;
    for (const char *p = json; p < namepos;) {
        const char *f = strstr(p, "\"url\"");
        if (!f || f >= namepos) break;
        urlpos = f;
        p = f + 5;
    }
    if (!urlpos) return 0;
    const char *v = strchr(urlpos + 5, ':');
    if (!v) return 0;
    v++;
    while (*v == ' ' || *v == '\t' || *v == '"') v++;
    snprintf(out, cap, "%.*s", (int)strcspn(v, "\"\r\n"), v);
    return out[0] != 0;
}

/* Parse one release JSON object (NUL-terminated copy): display version
 * from its title ("[BIN] v1.1.0" -> "1.1.0", falling back to the tag),
 * plus the .bin/sums asset URLs. Returns 1 when a bin asset was found. */
static int parse_release_block(char *block, char *tag, size_t cap) {
    char rawtag[128] = "";
    tag[0] = 0;
    g_api_elf_url[0] = 0;
    g_api_sums_url[0] = 0;
    g_elf_tag[0] = 0;
    if (json_value_string(block, "tag_name", rawtag, sizeof rawtag)) {
        snprintf(tag, cap, "%s", rawtag[0] == 'v' ? rawtag + 1 : rawtag);
        snprintf(g_elf_tag, sizeof g_elf_tag, "%s", rawtag);
    }
    /* Display the numeric version from the title; the tag ("bin-v1.1.0")
     * only routes the download. Only a numeric-looking title wins. */
    char rawname[128] = "";
    if (json_value_string(block, "name", rawname, sizeof rawname)) {
        const char *n = rawname;
        if (n[0] == '[') { /* "[BIN] v1.1.0" -> skip the bracket prefix */
            const char *cl = strchr(n, ']');
            if (cl) { n = cl + 1; while (*n == ' ') n++; }
        }
        if (n[0] == 'v') n++;
        if (*n >= '0' && *n <= '9') snprintf(tag, cap, "%s", n);
    }
    find_asset_url(block, ELF_NAME, g_api_elf_url, sizeof g_api_elf_url);
    find_asset_url(block, SUMS_NAME, g_api_sums_url, sizeof g_api_sums_url);
    return g_api_elf_url[0] != 0;
}

/* Parse "bin-v1.2.3" at p (just past the opening quote) into v[3]. */
static int parse_elf_tag_version(const char *p, int v[3]) {
    if (strncmp(p, "bin-v", 5) != 0) return 0;
    p += 5;
    for (int i = 0; i < 3; i++) {
        if (*p < '0' || *p > '9') return 0;
        v[i] = 0;
        while (*p >= '0' && *p <= '9') v[i] = v[i] * 10 + (*p++ - '0');
        if (i < 2) {
            if (*p != '.') return 0;
            p++;
        }
    }
    return *p == '"';
}

static void fetch_release_info(char *tag, size_t cap) {
    tag[0] = 0;
    g_api_elf_url[0] = 0;
    g_api_sums_url[0] = 0;
    g_elf_tag[0] = 0;
    /* The API lists releases by creation date, not by version: scan
     * every bin-vX.Y.Z tag and keep the highest version. Each release
     * object ends where the next "tag_name" begins; copy that slice
     * and parse it on its own. */
    char *list = NULL;
    if (download_mem_accept(API_LIST_URL, &list, "application/vnd.github+json") && list) {
        const char *best = NULL, *best_next = NULL;
        int best_v[3] = { -1, -1, -1 };
        for (const char *p = list; (p = strstr(p, "\"tag_name\"")) != NULL;) {
            const char *v = strchr(p, ':');
            if (!v) break;
            v++;
            while (*v == ' ' || *v == '\t' || *v == '"') v++;
            const char *next = strstr(p + 10, "\"tag_name\"");
            int ver[3];
            if (parse_elf_tag_version(v, ver) &&
                (ver[0] > best_v[0] ||
                 (ver[0] == best_v[0] && ver[1] > best_v[1]) ||
                 (ver[0] == best_v[0] && ver[1] == best_v[1] && ver[2] > best_v[2]))) {
                memcpy(best_v, ver, sizeof ver);
                best = p;
                best_next = next;
            }
            if (!next) break;
            p = next;
        }
        if (best) {
            size_t blen = best_next ? (size_t)(best_next - best) : strlen(best);
            char *block = malloc(blen + 1);
            if (block) {
                memcpy(block, best, blen);
                block[blen] = 0;
                int ok = parse_release_block(block, tag, cap);
                free(block);
                logf_("release info (list): tag=%s elf_asset=%s sums_asset=%s", tag,
                      g_api_elf_url[0] ? "found" : "missing",
                      g_api_sums_url[0] ? "found" : "missing");
                free(list);
                if (ok) return;
            }
        }
        free(list);
    }
    /* No usable bin-* release from the list; leave tag empty and let
     * the caller show the offline/Retry branch instead of guessing. */
    logf_("no bin-* release found in list");
}

/* Expected SHA-256 of the newest bin-v* payload: API asset URL first,
 * direct download URL for the found tag as fallback. */
static int fetch_expected_hash(char out[65]) {
    out[0] = 0;
    char *sums = NULL;
    int ok = 0;
    if (g_api_sums_url[0]) {
        ok = download_mem_api(g_api_sums_url, &sums);
        if (!ok) logf_("SHA256SUMS via API asset failed, trying direct URL");
    }
    if ((!ok || !sums) && g_elf_tag[0]) {
        free(sums);
        sums = NULL;
        char *url = strfmt(DOWNLOAD_URL_FMT "/%s", g_elf_tag, SUMS_NAME);
        ok = url && download_mem(url, &sums);
        free(url);
    }
    if (!ok || !sums) { logf_("SHA256SUMS download failed"); free(sums); return 0; }
    int found = parse_expected_hash(sums, out);
    free(sums);
    logf_("expected sha256: %s", found ? out : "(not found)");
    return found;
}

/* Download the newest bin-v* payload to `path`: API asset URL first (small
 * redirect headers), direct download URL for the found tag as fallback. */
static int download_elf_file(const char *path) {
    if (g_api_elf_url[0] && download_file_api(g_api_elf_url, path)) return 1;
    if (g_api_elf_url[0]) logf_("payload via API asset failed, trying direct URL");
    if (!g_elf_tag[0]) return 0;
    char *url = strfmt(DOWNLOAD_URL_FMT "/%s", g_elf_tag, ELF_NAME);
    int ok = url && download_file(url, path);
    free(url);
    return ok;
}

/* ------------------------------------------------------------------- IP */

/* This console's LAN IPv4, detected via a UDP "connect" (no traffic is
 * sent) + getsockname. Empty string when it cannot be determined. */
static char g_local_ip[48] = "";

static const char *local_ip(void) {
    if (g_local_ip[0]) return g_local_ip;
    if (!http_init()) return g_local_ip;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return g_local_ip;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(80);
    sa.sin_addr.s_addr = htonl(0x08080808u); /* 8.8.8.8: only picks the route */
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) == 0) {
        struct sockaddr_in mine;
        socklen_t ml = sizeof mine;
        if (getsockname(fd, (struct sockaddr *)&mine, &ml) == 0 && mine.sin_addr.s_addr != 0)
            inet_ntop(AF_INET, &mine.sin_addr, g_local_ip, sizeof g_local_ip);
    }
    close(fd);
    logf_("local ip: %s", g_local_ip[0] ? g_local_ip : "(unknown)");
    return g_local_ip;
}

/* Gallery address with the real LAN IP, e.g. http://192.168.1.106:8880/ */
static void gallery_url(char *out, size_t cap) {
    const char *ip = local_ip();
    if (ip[0]) snprintf(out, cap, "http://%s:8880/", ip);
    else snprintf(out, cap, "http://<PS4 IP>:8880/");
}

/* ------------------------------------------------- gallery control sockets */

static int gallery_running(void);
static void gallery_stop(void) {
    /* HTTP /stop first (best effort: its handler runs in a forked child
     * of the payload, whose filesystem writes this app may never see),
     * then the stop sentinel file — this app CAN write /data, and the
     * payload's accept loop exits on sight of the file. That is the
     * reliable half of the stop, mirroring BTAudio4's design. */
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd >= 0) {
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof sa);
        sa.sin_family = AF_INET;
        sa.sin_port = htons(GALLERY_PORT);
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        if (connect(fd, (struct sockaddr *)&sa, sizeof sa) == 0) {
            static const char req[] = "GET /stop HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
            (void)send(fd, req, strlen(req), 0);
            char buf[256];
            (void)recv(fd, buf, sizeof buf, 0);
        }
        close(fd);
    }
    {
        FILE *f = fopen(STOP_PATH, "wb");
        if (f) {
            fputs("stop\n", f);
            fclose(f);
            logf_("stop sentinel written");
        } else {
            logf_("stop sentinel write failed");
        }
    }
    /* Give the accept loop (250 ms poll) a moment to notice. */
    for (int i = 0; i < 10 && gallery_running(); i++) usleep(100 * 1000);
}

static int gallery_running(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return 0;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(GALLERY_PORT);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    struct timeval tv = { .tv_sec = 0, .tv_usec = 300000 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    int up = connect(fd, (struct sockaddr *)&sa, sizeof sa) == 0;
    close(fd);
    return up;
}

/* Immediate start through GoldHEN's BinLoader on loopback. BinLoader
 * accepts one payload per jailbreak boot, so callers check
 * gallery_running() first and only send when nothing is up. */
static int payload_send_loopback(const char *path) {
    size_t len = 0;
    unsigned char *data = slurp(path, &len);
    if (!data) return 0;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { free(data); return 0; }
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(BINLOADER_PORT);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    int ok = connect(fd, (struct sockaddr *)&sa, sizeof sa) == 0;
    size_t sent = 0;
    while (ok && sent < len) {
        ssize_t n = send(fd, data + sent, len - sent, 0);
        if (n <= 0) ok = 0;
        else sent += (size_t)n;
    }
    close(fd);
    free(data);
    logf_("loopback payload send: %s", ok ? "ok" : "failed");
    return ok;
}

/* ---------------------------------------------------------------- dialogs */

static int msg_dialog_open(OrbisMsgDialogParam *param) {
    int32_t irc = sceMsgDialogInitialize();
    int32_t orc = sceMsgDialogOpen(param);
    logf_("dialog open: init=0x%08x open=0x%08x", (unsigned)irc, (unsigned)orc);
    return orc == 0;
}

static void msg_dialog_wait(void) {
    while (sceMsgDialogUpdateStatus() != ORBIS_COMMON_DIALOG_STATUS_FINISHED)
        usleep(16 * 1000);
}

static void base_param(OrbisMsgDialogParam *param, OrbisMsgDialogMode mode) {
    memset(param, 0, sizeof *param);
    param->baseParam.size = sizeof param->baseParam;
    param->baseParam.magic = (uint32_t)(ORBIS_COMMON_DIALOG_MAGIC_NUMBER + (uint64_t)(uintptr_t)&param->baseParam);
    param->size = sizeof *param;
    param->mode = mode;
    /* Apollo leaves userId 0: NPXS22010 then takes the button layout
     * from the system setting. Passing the foreground uid made it
     * render the JP layout (Circle=enter) on this console. */
    param->userId = 0;
}

static void show_message(const char *text) {
    static OrbisMsgDialogParam param;
    static OrbisMsgDialogUserMessageParam user;
    base_param(&param, ORBIS_MSG_DIALOG_MODE_USER_MSG);
    memset(&user, 0, sizeof user);
    param.userMsgParam = &user;
    user.buttonType = ORBIS_MSG_DIALOG_BUTTON_TYPE_OK;
    user.msg = text;
    if (!msg_dialog_open(&param)) return;
    msg_dialog_wait();
    /* Apollo order: Close, then Terminate. The earlier SIGSYS crash was
     * the process exit path (fixed via LoadExec in app_exit), not this. */
    sceMsgDialogClose();
    sceMsgDialogTerminate();
    usleep(150 * 1000);
}

/* Poll GetResult (AFTER Close only, Apollo order) until rc==0.
 * Reading before Close poisons the result on this firmware: in the
 * 2.2.2 logs GetResult never succeeded in either position once the
 * before-Close polling ran. Apollo does a single read after Close. */
static int dialog_result_poll(OrbisMsgDialogResult *res, const char *where) {
    for (int i = 0; i < 300; i++) {
        memset(res, 0, sizeof *res);
        int32_t grc = sceMsgDialogGetResult(res);
        if (grc == 0) {
            const uint32_t *raw = (const uint32_t *)res;
            logf_("dialog answer (%s, try %d): mode=%d result=%d button=%d raw=[%08x %08x %08x %08x]",
                  where, i, (int)res->mode, (int)res->result, (int)res->buttonId,
                  raw[0], raw[1], raw[2], raw[3]);
            return 1;
        }
        usleep(16 * 1000);
    }
    logf_("dialog result not ready (%s)", where);
    return 0;
}

/* Two-button menu dialog with word labels (msg1 focused by default).
 * Apollo order: wait FINISHED, Close, then GetResult, then Terminate.
 * Returns the button id (1 = msg1, 2 = msg2), 0 when dismissed with
 * the back button (*canceled set), or -1 when the answer could not be
 * read (caller re-shows the menu — never act on an unreadable answer). */
static int ask_menu(const char *text, const char *msg1, const char *msg2, int *canceled) {
    OrbisMsgDialogParam param;
    OrbisMsgDialogUserMessageParam user;
    OrbisMsgDialogButtonsParam buttons;
    OrbisMsgDialogResult res;
    *canceled = 0;
    base_param(&param, ORBIS_MSG_DIALOG_MODE_USER_MSG);
    memset(&user, 0, sizeof user);
    memset(&buttons, 0, sizeof buttons);
    param.userMsgParam = &user;
    user.msg = text;
    user.buttonType = ORBIS_MSG_DIALOG_BUTTON_TYPE_2BUTTONS;
    buttons.msg1 = msg1;
    buttons.msg2 = msg2;
    user.buttonsParam = &buttons;
    if (!msg_dialog_open(&param)) return -1;
    msg_dialog_wait();
    sceMsgDialogClose();
    int have = dialog_result_poll(&res, "after Close");
    sceMsgDialogTerminate();
    usleep(150 * 1000);
    if (!have) {
        logf_("menu answer unreadable (mode=%d result=%d button=%d)",
              (int)res.mode, (int)res.result, (int)res.buttonId);
        return -1;
    }
    if (res.result == ORBIS_COMMON_DIALOG_RESULT_USER_CANCELED && res.buttonId == 0) {
        *canceled = 1;
        logf_("menu answer: back button");
        return 0;
    }
    logf_("menu answer: button=%d", (int)res.buttonId);
    return (int)res.buttonId;
}

/* --------------------------------------------------------------- AutoRun */

/* GoldHEN's AutoRun (2.4b18.10+): a "<payload path> = 1" line under
 * [AutoRun] in payloads.ini makes GoldHEN launch the payload from
 * /data/payloads every time it loads (every jailbreak). The .bin
 * format is accepted just like the old .elf (OneFamily ships this
 * way) — so after Install the gallery comes back on its own. */
static int segment_has(const char *seg, size_t n, const char *needle) {
    size_t nl = strlen(needle);
    if (nl > n) return 0;
    for (size_t i = 0; i + nl <= n; i++)
        if (!memcmp(seg + i, needle, nl)) return 1;
    return 0;
}

static int ensure_autorun(void) {
    size_t len = 0;
    char *ini = (char *)slurp(AUTORUN_INI, &len);
    if (!ini) {
        char *created = xstrdup("[AutoRun]\n" AUTORUN_LINE "\n");
        int ok = created && write_file_atomic(AUTORUN_INI, created, strlen(created));
        free(created);
        logf_("autorun: created ini ok=%d", ok);
        return ok;
    }
    ini = realloc(ini, len + 1);
    if (!ini) return 0;
    ini[len] = 0;
    if (strstr(ini, AUTORUN_LINE)) { free(ini); return 1; }
    char *out;
    const char *sec = strstr(ini, "[AutoRun]");
    if (sec) {
        const char *eol = strchr(sec, '\n');
        size_t at = eol ? (size_t)(eol - ini) + 1 : len;
        out = strfmt("%.*s" AUTORUN_LINE "\n%s", (int)at, ini, ini + at);
    } else {
        out = strfmt("[AutoRun]\n" AUTORUN_LINE "\n%s", ini);
    }
    free(ini);
    if (!out) return 0;
    int ok = write_file_atomic(AUTORUN_INI, out, strlen(out));
    free(out);
    logf_("autorun: ini updated ok=%d", ok);
    return ok;
}

/* Drop every AutoRun line for this gallery (the current .bin name and
 * the pre-1.1.0 .elf name left by the old installer); others untouched. */
static int remove_gallery_autorun(void) {
    size_t len = 0;
    char *ini = (char *)slurp(AUTORUN_INI, &len);
    if (!ini) return 1;
    char *out = malloc(len + 1);
    if (!out) { free(ini); return 0; }
    size_t o = 0, pos = 0;
    int changed = 0;
    while (pos < len) {
        size_t eol = pos;
        while (eol < len && ini[eol] != '\n') eol++;
        size_t line_end = eol < len ? eol + 1 : eol;
        if (segment_has(ini + pos, line_end - pos, ELF_NAME) ||
            segment_has(ini + pos, line_end - pos, "ps4-gallery.elf")) {
            changed = 1;
        } else {
            memcpy(out + o, ini + pos, line_end - pos);
            o += line_end - pos;
        }
        pos = line_end;
    }
    free(ini);
    int ok = !changed || write_file_atomic(AUTORUN_INI, out, o);
    free(out);
    logf_("autorun: removed ok=%d", ok);
    return ok;
}

/* ------------------------------------------------------- built-in copy */

/* Payload copy shipped inside this PKG (pkg/Makefile puts the .bin at
 * the package root, i.e. /app0). It is the offline fallback target:
 * when GitHub is unreachable, Install installs this build instead of
 * giving up, so a fresh PKG works with no internet at all. */
static char g_embedded_hash[65] = "";
static char g_embedded_ver[64] = "";
static int g_embedded_ok = 0;

static void probe_embedded(void) {
    g_embedded_ok = 0;
    if (!file_exists(EMBEDDED_PATH)) return;
    if (!sha256_file_hex(EMBEDDED_PATH, g_embedded_hash)) return;
    payload_version_of(EMBEDDED_PATH, g_embedded_ver, sizeof g_embedded_ver);
    g_embedded_ok = 1;
    logf_("embedded payload: version=%s sha256=%.12s", g_embedded_ver, g_embedded_hash);
}

/* ---------------------------------------------------------------- actions */

/* Verify + install the payload file at `src` (the downloaded temp
 * file, or the built-in copy in /app0) and start it. Returns 1 on
 * success. Failures are shown to the user. */
static int install_payload_file(const char *src, const char *expected) {
    char actual[65] = "";
    if (!sha256_file_hex(src, actual) || strcmp(actual, expected) != 0) {
        logf_("checksum mismatch (%s): expected %s got %s", src, expected, actual);
        show_message("Checksum mismatch — the payload file is corrupt or was altered.\n\nNothing was installed.");
        return 0;
    }
    logf_("checksum ok (%s...)", expected);
    size_t len = 0;
    unsigned char *data = slurp(src, &len);
    if (!data || !write_file_atomic(PAYLOAD_PATH, data, len)) {
        free(data);
        show_message("Could not write the payload to /data/payloads.\n\nNothing was changed.");
        return 0;
    }
    free(data);
    int ok_auto = ensure_autorun();
    logf_("install: payload written, autorun=%d", ok_auto);

    char ver[64] = "";
    payload_version_of(PAYLOAD_PATH, ver, sizeof ver);
    if (gallery_running()) gallery_stop();
    int sent = payload_send_loopback(PAYLOAD_PATH);
    int running = 0;
    if (sent) {
        usleep(1000 * 1000);
        running = gallery_running();
    }
    char text[1024];
    char versuf[80] = "";
    if (ver[0]) snprintf(versuf, sizeof versuf, " v%s", ver);
    char gurl[96];
    gallery_url(gurl, sizeof gurl);
    snprintf(text, sizeof text,
             "Installed%s.\n\n"
             "Gallery: %s (from a phone or computer on the same network)\n"
             "%s",
             versuf, gurl,
             running ? "Status: running now."
                     : ok_auto ? "Status: will auto-start with GoldHEN after each jailbreak."
                               : "Status: open this app again and press Install to start it.");
    show_message(text);
    return 1;
}

/* Online path: download the newest bin-v* payload, then install it. */
static int install_known_hash(const char *expected) {
    if (!download_elf_file(TMP_ELF)) {
        show_message("Download failed.\n\n"
                     "Could not download ps4-gallery.bin from GitHub.\n"
                     "Check the internet connection and try again.\n\n"
                     "Details: /data/ps4-gallery/launcher.log");
        return 0;
    }
    int ok = install_payload_file(TMP_ELF, expected);
    unlink(TMP_ELF);
    return ok;
}

/* Offline path: install the copy built into this PKG. */
static int install_embedded(void) {
    if (!g_embedded_ok) return 0;
    logf_("installing built-in payload (version=%s)", g_embedded_ver);
    return install_payload_file(EMBEDDED_PATH, g_embedded_hash);
}

/* Delete the payload after confirmation; report only the result. */
static void do_delete(void) {
    logf_("delete confirmed, removing payload");
    gallery_stop();
    int ok_auto = remove_gallery_autorun();
    int ok_file = unlink(PAYLOAD_PATH) == 0 || !file_exists(PAYLOAD_PATH);
    unlink(TMP_ELF);
    logf_("delete: file=%d autorun=%d", ok_file, ok_auto);
    show_message(ok_file
        ? "Gallery payload deleted.\n\nLaunch this app again any time to download it back."
        : "Could not delete the payload file.\n\nSee /data/ps4-gallery/launcher.log for details.");
}

/* ------------------------------------------------------------------ main */

/* Exit the app the way RommPS's PS4 launcher does: LoadExec("exit")
 * replaces this process via the system service. A plain return from
 * main goes through libc exit() -> _Exit -> _exit@plt, which faults
 * with SIGSYS on this firmware once the dialog/network subsystems were
 * used (CE-34870-0; klog BrF points at the _exit PLT stub, and the
 * OpenOrbis dialogs sample likewise never returns from main). If
 * LoadExec ever returns, sleep forever instead of falling into exit(). */
static void app_exit(void) {
    logf_("exit via sceSystemServiceLoadExec");
    sceSystemServiceLoadExec("exit", NULL);
    for (;;) usleep(1000 * 1000);
}

static void version_label(char *out, size_t cap, const char *ver, const char *fallback) {
    /* Prefix "v" only for numeric versions ("1.0.0" -> "v1.0.0"). */
    if (ver && ver[0] >= '0' && ver[0] <= '9') snprintf(out, cap, "v%s", ver);
    else if (ver && ver[0]) snprintf(out, cap, "%s", ver);
    else snprintf(out, cap, "%s", fallback);
}

/* Delete confirmation: Cancel (default focus) / Delete.
 * Returns 1 when the payload was deleted, 0 to go back to the menu. */
static int do_delete_flow(void) {
    char text[768];
    snprintf(text, sizeof text,
             "Delete the gallery payload?\n\n"
             "This stops the gallery and deletes ps4-gallery.bin.\n"
             "This app stays installed, so you can reinstall any time.");
    text[sizeof text - 1] = 0;
    int canceled = 0;
    int b = ask_menu(text, "Cancel", "Delete", &canceled);
    if (b != ORBIS_MSG_DIALOG_BUTTON_ID_BUTTON2) return 0;
    do_delete();
    return 1;
}

int main(void) {
    sceSystemServiceHideSplashScreen();
    mkdir(DATA_DIR, 0777);
    mkdir("/data/payloads", 0777);
    logf_("PS4 Capture Gallery Web updater %s (auto-update)", APP_VERSION);

    /* Apollo init order: load MESSAGE_DIALOG, then the
     * INTERNAL_COMMON_DIALOG module, then sceCommonDialogInitialize().
     * We previously skipped the internal load; without it NPXS22010
     * renders the JP button layout (Circle=enter) even though the
     * system assignment is Cross. Log both return codes. */
    int32_t lrc1 = sceSysmoduleLoadModule(ORBIS_SYSMODULE_MESSAGE_DIALOG);
    int32_t lrc2 = sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_COMMON_DIALOG);
    int32_t irc = sceCommonDialogInitialize();
    logf_("dialog init: load_msg=0x%08x load_internal_cdlg=0x%08x common_init=0x%08x",
          (unsigned)lrc1, (unsigned)lrc2, (unsigned)irc);
    probe_embedded();

    for (;;) {
        int has_payload = file_exists(PAYLOAD_PATH);
        char local_ver[64] = "", local_hash[65] = "";
        if (has_payload) {
            payload_version_of(PAYLOAD_PATH, local_ver, sizeof local_ver);
            sha256_file_hex(PAYLOAD_PATH, local_hash);
        }
        char inst_str[96], remote_str[96];
        version_label(inst_str, sizeof inst_str, has_payload ? local_ver : NULL,
                      has_payload ? "unknown version" : "not installed");

        char remote_ver[64] = "", expected[65] = "";
        fetch_release_info(remote_ver, sizeof remote_ver);
        int checked = fetch_expected_hash(expected);
        /* Target build: the GitHub release when online, otherwise the
         * copy built into this PKG — Install then works fully offline. */
        char target_hash[65] = "";
        int have_target = 0;
        if (checked && expected[0]) {
            snprintf(target_hash, sizeof target_hash, "%s", expected);
            have_target = 1;
        } else if (g_embedded_ok) {
            snprintf(target_hash, sizeof target_hash, "%s", g_embedded_hash);
            snprintf(remote_ver, sizeof remote_ver, "%s", g_embedded_ver);
            have_target = 1;
        }
        const char *remote_label = checked ? "Latest release on GitHub" : "Built-in copy";
        version_label(remote_str, sizeof remote_str, remote_ver, "unknown (offline?)");
        int up_to_date = has_payload && have_target && local_hash[0] && !strcmp(local_hash, target_hash);
        /* A hand-installed payload may predate the version tag; when its
         * hash matches the release it IS that version — say so. */
        if (up_to_date && remote_ver[0])
            version_label(inst_str, sizeof inst_str, remote_ver, inst_str);
        logf_("state: has=%d version=%s sha256=%.12s remote=%s checked=%d embedded=%d up_to_date=%d",
              has_payload, local_ver, local_hash, remote_ver, checked, g_embedded_ok, up_to_date);

        if (have_target && !up_to_date) {
            /* Missing or outdated: Install/Update / Exit. */
            char text[1200];
            snprintf(text, sizeof text,
                     "PS4 Capture Gallery Web\n\n"
                     "Installed: %s\n"
                     "%s: %s\n\n"
                     "%s",
                     inst_str, remote_label, remote_str,
                     has_payload ? "A newer build is available (installed copy differs)."
                                 : "No gallery payload is installed yet.");
            text[sizeof text - 1] = 0;
            int canceled = 0;
            int b = ask_menu(text, has_payload ? "Update" : "Install", "Exit", &canceled);
            if (b < 0) continue; /* unreadable answer: show the menu again */
            if (b == ORBIS_MSG_DIALOG_BUTTON_ID_BUTTON1) {
                if (checked) {
                    logf_("%s confirmed, downloading payload",
                          has_payload ? "update" : "install");
                    install_known_hash(expected);
                } else {
                    logf_("%s confirmed, installing built-in payload",
                          has_payload ? "update" : "install");
                    install_embedded();
                }
            }
            logf_("install/update branch done (answer=%d canceled=%d), exit", b, canceled);
            app_exit();
        }

        if (up_to_date) {
            /* Installed and current: start it if needed, then OK / Delete.
             * Opening this app starts the gallery (one BinLoader send);
             * if BinLoader's one-shot slot was already spent this boot
             * by another payload, the send simply does nothing. */
            if (!gallery_running()) {
                logf_("up to date but not running: starting via BinLoader");
                if (payload_send_loopback(PAYLOAD_PATH)) {
                    usleep(1000 * 1000);
                }
            }
            char gurl[96], text[1200];
            gallery_url(gurl, sizeof gurl);
            snprintf(text, sizeof text,
                     "PS4 Capture Gallery Web\n\n"
                     "Installed: %s\n"
                     "%s: %s\n\n"
                     "You are up to date.\nStatus: %s\n"
                     "Gallery: %s (from a phone or computer on the same network)",
                     inst_str, remote_label, remote_str,
                     gallery_running() ? "running"
                                       : "not running — reopen this app after a fresh jailbreak",
                     gurl);
            text[sizeof text - 1] = 0;
            int canceled = 0;
            int b = ask_menu(text, "OK", "Delete", &canceled);
            if (b < 0) continue; /* unreadable answer: show the menu again */
            if (b == ORBIS_MSG_DIALOG_BUTTON_ID_BUTTON2) {
                if (do_delete_flow()) app_exit();
                continue;
            }
            logf_("up to date, exit (answer=%d canceled=%d)", b, canceled);
            app_exit();
        }

        /* No target build at all (GitHub unreachable AND the built-in
         * copy missing/corrupt — should never happen): Retry / Delete. */
        logf_("no target build available");
        {
            char text[1200];
            snprintf(text, sizeof text,
                     "PS4 Capture Gallery Web\n\n"
                     "Installed: %s\n\n"
                     "Could not check for updates and no built-in copy was found.",
                     inst_str);
            text[sizeof text - 1] = 0;
            int canceled = 0;
            int b = ask_menu(text, "Retry", "Delete", &canceled);
            if (b < 0) continue; /* unreadable answer: show the menu again */
            if (b == ORBIS_MSG_DIALOG_BUTTON_ID_BUTTON2) {
                if (do_delete_flow()) app_exit();
                continue;
            }
            if (b == ORBIS_MSG_DIALOG_BUTTON_ID_BUTTON1) continue;
            logf_("offline branch done (answer=%d canceled=%d), exit", b, canceled);
            app_exit();
        }
    }
}
