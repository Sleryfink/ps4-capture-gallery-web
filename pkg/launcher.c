/*
 * PS4 Capture Gallery Web — simple PKG updater app.
 *
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * On launch this app checks the latest GitHub release and brings
 * /data/payloads/ps4-gallery.elf up to date automatically:
 *   - missing payload, or installed SHA-256 different from the release:
 *     download ps4-gallery.elf, verify SHA-256, atomically replace it,
 *     ensure the GoldHEN AutoRun line, restart a running gallery via
 *     /stop + BinLoader loopback (best effort)
 *   - menu chain (two word buttons per dialog, confirm = system enter
 *     button, back = the other one; inverted on JP-assigned consoles):
 *     missing/outdated -> Install|Update / Exit; up to date -> OK / Delete;
 *     Delete -> Cancel / Delete; offline -> Retry / Delete
 *
 * Release check uses the GitHub API asset URLs first (small redirect
 * headers) and falls back to plain /releases/latest/download URLs.
 * Up-to-date == installed hash equals the hash in SHA256SUMS.txt.
 * Delete stops the gallery, drops the AutoRun line and unlinks the ELF;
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
#include <orbis/UserService.h>

#ifndef APP_VERSION
#define APP_VERSION "2.4.8"
#endif

#define REPO_URL     "https://github.com/Sleryfink/ps4-capture-gallery-web"
/* Payload releases are tagged elf-vX.Y.Z (the installer PKG lives under
 * pkg-vX.Y.Z). The app lists releases and picks the newest elf-* one,
 * so a PKG release can never be mistaken for the payload release and
 * old elf releases stay available. The bare "elf" tag is only a
 * legacy fallback. */
#define API_LIST_URL "https://api.github.com/repos/Sleryfink/ps4-capture-gallery-web/releases?per_page=30"
#define API_URL      "https://api.github.com/repos/Sleryfink/ps4-capture-gallery-web/releases/tags/elf"
#define LATEST_URL   REPO_URL "/releases/tag/elf"
#define DOWNLOAD_URL REPO_URL "/releases/download/elf"
#define ELF_NAME     "ps4-gallery.elf"
#define SUMS_NAME    "SHA256SUMS.txt"

#define DATA_DIR      "/data/ps4-gallery"
#define LOG_PATH      DATA_DIR "/launcher.log"
#define TMP_ELF       DATA_DIR "/ps4-gallery.elf.tmp"
#define PAYLOAD_PATH  "/data/payloads/" ELF_NAME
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

static int32_t g_user_id = -1;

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

/* Version tag inside the payload ELF ("PS4_GALLERY_VERSION=1.2.3"), for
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

/* One GET attempt. With follow!=0 the template auto-follows redirects
 * (GitHub release assets 302 to a CDN); a leftover 3xx still reports its
 * Location through `redirect`. With follow==0 the first response is
 * returned as-is (used to read the /releases/latest tag).
 * Body goes to dst_path, or to *dst_mem, or is discarded. */
static int http_get_once(const char *url, const char *dst_path, char **dst_mem,
                         const char *accept, int follow, char *redirect,
                         size_t redirect_cap, int32_t *status_out) {
    int tpl = 0, conn = 0, req = 0, ok = 0;
    FILE *f = NULL;
    char *mem = NULL;
    size_t mem_len = 0, mem_cap = 0;
    redirect[0] = 0;
    if (status_out) *status_out = 0;

    tpl = sceHttpCreateTemplate(g_http_ctx, "Mozilla/5.0 (PlayStation 4)", ORBIS_HTTP_VERSION_1_1, 1);
    if (tpl < 0) { logf_("http template: 0x%08x", tpl); return 0; }
    /* github.com's release redirect carries ~5.6 KB of headers (4 KB CSP);
     * the default header limit is 5000 bytes. 0x2000 on the template is
     * the proven value used by elfldr/elf-arsenal. */
    sceHttpSetResponseHeaderMaxSize(tpl, 0x2000);
    sceHttpSetAutoRedirect(tpl, follow ? 1 : 0);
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
    if (status_out) *status_out = status;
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
                          1, redirect, sizeof redirect, NULL)) return 1;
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

/* Fallback latest tag ("1.2.3", leading v stripped) from the Location
 * header of GET /releases/latest. Empty on any failure. */
static void fetch_latest_tag_direct(char *out, size_t cap) {
    out[0] = 0;
    if (!http_init()) { logf_("http init failed (tag)"); return; }
    char redirect[2048];
    int32_t status = 0;
    http_get_once(LATEST_URL, NULL, NULL, NULL, 0, redirect, sizeof redirect, &status);
    const char *tag = strstr(redirect, "/tag/");
    if (tag) {
        tag += 5;
        snprintf(out, cap, "%.*s", (int)strcspn(tag, "/?#\r\n "), tag);
        if (out[0] == 'v') memmove(out, out + 1, strlen(out));
    }
    logf_("latest tag (direct): status=%d tag=%s", (int)status, out[0] ? out : "(none)");
}

/* API asset URLs from the latest-release JSON; empty when unavailable. */
static char g_api_elf_url[2048] = "";
static char g_api_sums_url[2048] = "";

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

/* Latest release tag + API asset URLs. Falls back to the direct
 * /releases/latest redirect for the tag when the API call fails. */
/* Parse one release JSON object (NUL-terminated copy): display version
 * from its title ("[ELF] v1.0.0" -> "1.0.0", falling back to the tag),
 * plus the ELF/sums asset URLs. Returns 1 when an elf asset was found. */
static int parse_release_block(char *block, char *tag, size_t cap) {
    char rawtag[128] = "";
    tag[0] = 0;
    if (json_value_string(block, "tag_name", rawtag, sizeof rawtag))
        snprintf(tag, cap, "%s", rawtag[0] == 'v' ? rawtag + 1 : rawtag);
    /* Display the numeric version from the title; the tag ("elf-v1.0.0")
     * only routes the download. Only a numeric-looking title wins. */
    char rawname[128] = "";
    if (json_value_string(block, "name", rawname, sizeof rawname)) {
        const char *n = rawname;
        if (n[0] == '[') { /* "[ELF] v1.0.0" -> skip the bracket prefix */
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

static void fetch_release_info(char *tag, size_t cap) {
    tag[0] = 0;
    g_api_elf_url[0] = 0;
    g_api_sums_url[0] = 0;
    /* Newest-first list from the API: take the first release whose tag
     * starts with "elf-". Each release object ends where the next
     * "tag_name" begins; copy that slice and parse it on its own. */
    char *list = NULL;
    if (download_mem_accept(API_LIST_URL, &list, "application/vnd.github+json") && list) {
        for (const char *p = list; (p = strstr(p, "\"tag_name\"")) != NULL;) {
            const char *v = strchr(p, ':');
            if (!v) break;
            v++;
            while (*v == ' ' || *v == '\t' || *v == '"') v++;
            const char *next = strstr(p + 10, "\"tag_name\"");
            if (strncmp(v, "elf-", 4) == 0) {
                size_t blen = next ? (size_t)(next - p) : strlen(p);
                char *block = malloc(blen + 1);
                if (!block) break;
                memcpy(block, p, blen);
                block[blen] = 0;
                int ok = parse_release_block(block, tag, cap);
                free(block);
                logf_("release info (list): tag=%s elf_asset=%s sums_asset=%s", tag,
                      g_api_elf_url[0] ? "found" : "missing",
                      g_api_sums_url[0] ? "found" : "missing");
                free(list);
                if (ok) return;
                break; /* newest elf-* found but unusable: legacy fallback */
            }
            if (!next) break;
            p = next;
        }
        free(list);
    }
    /* Legacy fallback: the bare "elf" tag, then the web redirect. */
    char *api = NULL;
    if (download_mem_accept(API_URL, &api, "application/vnd.github+json") && api &&
        parse_release_block(api, tag, cap)) {
        logf_("release info (legacy elf tag): tag=%s", tag);
        free(api);
        return;
    }
    free(api);
    logf_("GitHub API release check failed, falling back to latest redirect");
    fetch_latest_tag_direct(tag, cap);
}

/* Expected SHA-256 of the latest release ELF: API asset URL first,
 * plain latest/download URL as fallback. */
static int fetch_expected_hash(char out[65]) {
    out[0] = 0;
    char *sums = NULL;
    int ok = 0;
    if (g_api_sums_url[0]) {
        ok = download_mem_api(g_api_sums_url, &sums);
        if (!ok) logf_("SHA256SUMS via API asset failed, trying direct URL");
    }
    if (!ok || !sums) {
        free(sums);
        sums = NULL;
        char *url = strfmt("%s/%s", DOWNLOAD_URL, SUMS_NAME);
        ok = url && download_mem(url, &sums);
        free(url);
    }
    if (!ok || !sums) { logf_("SHA256SUMS download failed"); free(sums); return 0; }
    int found = parse_expected_hash(sums, out);
    free(sums);
    logf_("latest expected sha256: %s", found ? out : "(not found)");
    return found;
}

/* Download the latest ELF to `path`: API asset URL first (small redirect
 * headers), plain latest/download URL as fallback. */
static int download_elf_file(const char *path) {
    if (g_api_elf_url[0] && download_file_api(g_api_elf_url, path)) return 1;
    if (g_api_elf_url[0]) logf_("ELF via API asset failed, trying direct URL");
    char *url = strfmt("%s/%s", DOWNLOAD_URL, ELF_NAME);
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

static void gallery_stop(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return;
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

/* Best-effort immediate start through GoldHEN's BinLoader on loopback;
 * AutoRun at the next jailbreak is the reliable path. */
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

/* ---------------------------------------------------------------- AutoRun */

static int ensure_autorun(void) {
    size_t len = 0;
    char *ini = (char *)slurp(AUTORUN_INI, &len);
    if (!ini) {
        char *created = xstrdup("[AutoRun]\n" AUTORUN_LINE "\n");
        int ok = created && write_file_atomic(AUTORUN_INI, created, strlen(created));
        free(created);
        return ok;
    }
    ini = realloc(ini, len + 1);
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
    return ok;
}

static int segment_has(const char *seg, size_t n, const char *needle) {
    size_t nl = strlen(needle);
    if (nl > n) return 0;
    for (size_t i = 0; i + nl <= n; i++)
        if (!memcmp(seg + i, needle, nl)) return 1;
    return 0;
}

/* Drop every line mentioning the payload ELF; other entries untouched. */
static int remove_autorun_line(void) {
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
        if (segment_has(ini + pos, line_end - pos, ELF_NAME)) {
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
    if (!msg_dialog_open(&param)) return 0;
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

/* ---------------------------------------------------------------- actions */

/* Download + verify + install the latest ELF, given its expected hash.
 * Returns 1 on success. Failures are shown to the user. */
static int install_known_hash(const char *expected) {
    int ok = download_elf_file(TMP_ELF);
    if (!ok) {
        show_message("Download failed.\n\n"
                     "Could not download ps4-gallery.elf from GitHub.\n"
                     "Check the internet connection and try again.\n\n"
                     "Details: /data/ps4-gallery/launcher.log");
        return 0;
    }
    char actual[65] = "";
    if (!sha256_file_hex(TMP_ELF, actual) || strcmp(actual, expected) != 0) {
        logf_("checksum mismatch: expected %s got %s", expected, actual);
        unlink(TMP_ELF);
        show_message("Checksum mismatch — the download is corrupt or was altered.\n\nNothing was installed.");
        return 0;
    }
    logf_("checksum ok (%s...)", expected);
    size_t len = 0;
    unsigned char *data = slurp(TMP_ELF, &len);
    if (!data || !write_file_atomic(PAYLOAD_PATH, data, len)) {
        free(data);
        show_message("Could not write the payload to /data/payloads.\n\nNothing was changed.");
        return 0;
    }
    free(data);
    unlink(TMP_ELF);
    int ok_ini = ensure_autorun();
    logf_("install: payload written, autorun=%d", ok_ini);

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
             "%s\n"
             "%s",
             versuf, gurl,
             running ? "Status: running now."
                     : "Status: will start automatically with GoldHEN (AutoRun).",
             ok_ini ? "" :
                 "WARNING: the AutoRun entry could not be written — start the payload from the GoldHEN menu.");
    show_message(text);
    return 1;
}

/* Delete the payload. The caller asks first (standard Yes/No dialog);
 * this only performs the removal and reports the result. */
static void do_delete(void) {
    logf_("delete confirmed, removing payload");
    gallery_stop();
    int ok_ini = remove_autorun_line();
    int ok_file = unlink(PAYLOAD_PATH) == 0 || !file_exists(PAYLOAD_PATH);
    unlink(TMP_ELF);
    logf_("delete: autorun=%d file=%d", ok_ini, ok_file);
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

/* System enter-button assignment (Settings) and language, log only:
 * sceMsgDialog draws its own icons from the firmware and does not
 * always follow this setting, so the dialog must be read as-is
 * (Apollo-style) rather than adapted by inversion. */
static void read_system_params(void) {
    int32_t v = -1, lang = -1;
    int32_t rc1 = sceSystemServiceParamGetInt(ORBIS_SYSTEM_SERVICE_PARAM_ID_ENTER_BUTTON_ASSIGN, &v);
    const char *what = v == ORBIS_SYSTEM_PARAM_ENTER_BUTTON_ASSIGN_CROSS ? "cross"
                     : v == ORBIS_SYSTEM_PARAM_ENTER_BUTTON_ASSIGN_CIRCLE ? "circle" : "?";
    int32_t rc2 = sceSystemServiceParamGetInt(ORBIS_SYSTEM_SERVICE_PARAM_ID_LANG, &lang);
    logf_("sysparam: enter_button_assign rc=0x%08x value=%d (%s), lang rc=0x%08x value=%d",
          (unsigned)rc1, (int)v, what, (unsigned)rc2, (int)lang);
}



static void version_label(char *out, size_t cap, const char *ver, const char *fallback) {
    /* Prefix "v" only for numeric versions ("1.0.0" -> "v1.0.0"); the
     * payload release tag is the plain word "elf", which must print
     * as-is instead of "velf". */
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
             "This stops the gallery, removes it from AutoRun and deletes ps4-gallery.elf.\n"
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

    sceUserServiceInitialize(NULL);
    int32_t uid;
    /* Logged for diagnostics only: dialogs open with userId=0 (Apollo
     * style, see base_param). The foreground uid resolves fine here
     * (491570279 on the owner's console) and is not the JP-layout cause. */
    if (sceUserServiceGetForegroundUser(&uid) == 0 && uid != -1 && uid != 0xff) g_user_id = uid;
    else if (sceUserServiceGetInitialUser(&uid) == 0 && uid != -1 && uid != 0xff) g_user_id = uid;
    else g_user_id = 0;
    logf_("foreground user id: %d (dialogs use userId=0)", (int)g_user_id);
    /* Apollo init order (source/main.c): load MESSAGE_DIALOG, then the
     * INTERNAL_COMMON_DIALOG module, then sceCommonDialogInitialize().
     * We previously skipped the internal load; without it NPXS22010
     * renders the JP button layout (Circle=enter) even though the
     * system assignment is Cross. Log both return codes. */
    int32_t lrc1 = sceSysmoduleLoadModule(ORBIS_SYSMODULE_MESSAGE_DIALOG);
    int32_t lrc2 = sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_COMMON_DIALOG);
    int32_t irc = sceCommonDialogInitialize();
    logf_("dialog init: load_msg=0x%08x load_internal_cdlg=0x%08x common_init=0x%08x",
          (unsigned)lrc1, (unsigned)lrc2, (unsigned)irc);
    read_system_params();

    for (;;) {
        int has_payload = file_exists(PAYLOAD_PATH);
        char local_ver[64] = "", local_hash[65] = "";
        if (has_payload) {
            payload_version_of(PAYLOAD_PATH, local_ver, sizeof local_ver);
            sha256_file_hex(PAYLOAD_PATH, local_hash);
        }
        char inst_str[96], latest_str[96];
        version_label(inst_str, sizeof inst_str, has_payload ? local_ver : NULL,
                      has_payload ? "unknown version" : "not installed");

        char latest_ver[64] = "", expected[65] = "";
        fetch_release_info(latest_ver, sizeof latest_ver);
        int checked = fetch_expected_hash(expected);
        version_label(latest_str, sizeof latest_str, latest_ver, "unknown (offline?)");
        int up_to_date = has_payload && checked && local_hash[0] && !strcmp(local_hash, expected);
        /* A hand-installed payload may predate the version tag; when its
         * hash matches the release it IS that version — say so. */
        if (up_to_date && latest_ver[0])
            version_label(inst_str, sizeof inst_str, latest_ver, inst_str);
        logf_("state: has=%d version=%s sha256=%.12s latest=%s checked=%d up_to_date=%d",
              has_payload, local_ver, local_hash, latest_ver, checked, up_to_date);

        if (checked && !up_to_date) {
            /* Missing or outdated: Install/Update / Exit. */
            char text[1200];
            snprintf(text, sizeof text,
                     "PS4 Capture Gallery Web\n\n"
                     "Installed: %s\n"
                     "Latest release on GitHub: %s\n\n"
                     "%s",
                     inst_str, latest_str,
                     has_payload ? "A newer release is available."
                                 : "No gallery payload is installed yet.");
            text[sizeof text - 1] = 0;
            int canceled = 0;
            int b = ask_menu(text, has_payload ? "Update" : "Install", "Exit", &canceled);
            if (b < 0) continue; /* unreadable answer: show the menu again */
            if (b == ORBIS_MSG_DIALOG_BUTTON_ID_BUTTON1) {
                logf_("%s confirmed, downloading latest release",
                      has_payload ? "update" : "install");
                install_known_hash(expected);
            }
            logf_("install/update branch done (answer=%d canceled=%d), exit", b, canceled);
            app_exit();
        }

        if (up_to_date) {
            /* Installed and current: OK / Delete. */
            char gurl[96], text[1200];
            gallery_url(gurl, sizeof gurl);
            snprintf(text, sizeof text,
                     "PS4 Capture Gallery Web\n\n"
                     "Installed: %s\n"
                     "Latest release on GitHub: %s\n\n"
                     "You are up to date.\nStatus: %s\n"
                     "Gallery: %s (from a phone or computer on the same network)",
                     inst_str, latest_str,
                     gallery_running() ? "running" : "starts with GoldHEN AutoRun",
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

        /* Could not reach GitHub / no hash: Retry / Delete. */
        logf_("release check unavailable");
        {
            char text[1200];
            snprintf(text, sizeof text,
                     "PS4 Capture Gallery Web\n\n"
                     "Installed: %s\n"
                     "Latest release on GitHub: %s\n\n"
                     "Could not check the latest release (offline?).",
                     inst_str, latest_str);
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
