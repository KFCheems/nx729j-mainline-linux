/*
 * nx-smsd.c — Pure-C Real-Time Two-Way SMS & Voice Call Alert Daemon
 * Target: RedMagic 8 Pro (NX729J) — SM8550 Mainline Linux
 *
 * Features:
 *   - Real-time D-Bus watcher (ModemManager Messaging.Added & Voice.CallAdded)
 *     + 30s fallback poll (multipart SMS completion & ModemManager restarts)
 *   - Two-way 5G IMS SMS sending via `--send NUMBER TEXT` (UTF-8 safe temp file)
 *   - Feishu interactive card forwarding (via on-demand curl; zero TLS RAM overhead)
 *   - Compatible with /var/lib/nx-smsd/history.json & /run/nx729j-sms.json
 *   - Config via env or /etc/nx-smsd.conf (FEISHU_WEBHOOK_URL, NX_SMS_KEYWORD)
 *
 * Compile:
 *   gcc -O2 -Wall -Wextra -o nx-smsd nx-smsd.c -lpthread && strip nx-smsd
 */

#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define STATE_DIR      "/var/lib/nx-smsd"
#define HISTORY_FILE   "/var/lib/nx-smsd/history.json"
#define RUN_FILE       "/run/nx729j-sms.json"
#define CONF_FILE      "/etc/nx-smsd.conf"
#define DEFAULT_FSH_PY "/home/ai/bin/feishu.py"
#define FEEDBACK_BIN   "/usr/local/bin/nx-feedback"

#define MAX_SEEN       300
#define MAX_MESSAGES   100
#define MAX_SENT       100
#define MAX_CALLS      50
#define MAX_SEEN_CALLS 200

static volatile sig_atomic_t g_running = 1;
static int g_wake_pipe[2] = {-1, -1};
static int g_poll_interval = 30;
static bool g_delete_after_forward = true;
static char g_keyword[128] = "";
static char g_webhook_conf[512] = "";

/* ==================== Logging & Time ==================== */

static void now_str(char *buf, size_t sz) {
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(buf, sz, "%Y-%m-%d %H:%M:%S", &tm);
}

static void log_msg(const char *fmt, ...) {
    char ts[32];
    now_str(ts, sizeof(ts));
    printf("[%s] ", ts);
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
}

static void wake_main(void) {
    if (g_wake_pipe[1] >= 0) {
        char b = 1;
        ssize_t r = write(g_wake_pipe[1], &b, 1);
        (void)r;
    }
}

static void handle_sig(int sig) {
    (void)sig;
    g_running = 0;
    wake_main();
}

/* ==================== Dynamic String Buffer ==================== */

typedef struct {
    char  *data;
    size_t len;
    size_t cap;
} sbuf_t;

static void sb_init(sbuf_t *sb, size_t cap) {
    sb->cap = cap < 64 ? 64 : cap;
    sb->data = malloc(sb->cap);
    sb->len = 0;
    if (sb->data) sb->data[0] = '\0';
}

static void sb_free(sbuf_t *sb) {
    free(sb->data);
    sb->data = NULL;
    sb->len = sb->cap = 0;
}

static void sb_reserve(sbuf_t *sb, size_t add) {
    if (sb->len + add + 1 <= sb->cap) return;
    size_t ncap = sb->cap * 2;
    while (ncap < sb->len + add + 1) ncap *= 2;
    char *p = realloc(sb->data, ncap);
    if (!p) return;
    sb->data = p;
    sb->cap = ncap;
}

static void sb_append_n(sbuf_t *sb, const char *s, size_t n) {
    if (!s || !n) return;
    sb_reserve(sb, n);
    if (!sb->data) return;
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void sb_append(sbuf_t *sb, const char *s) {
    if (s) sb_append_n(sb, s, strlen(s));
}

static void sb_append_c(sbuf_t *sb, char c) {
    sb_reserve(sb, 1);
    if (!sb->data) return;
    sb->data[sb->len++] = c;
    sb->data[sb->len] = '\0';
}

static void sb_append_json_str(sbuf_t *sb, const char *s) {
    sb_append_c(sb, '"');
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
            switch (*p) {
                case '"':  sb_append(sb, "\\\""); break;
                case '\\': sb_append(sb, "\\\\"); break;
                case '\b': sb_append(sb, "\\b");  break;
                case '\f': sb_append(sb, "\\f");  break;
                case '\n': sb_append(sb, "\\n");  break;
                case '\r': sb_append(sb, "\\r");  break;
                case '\t': sb_append(sb, "\\t");  break;
                default:
                    if (*p < 0x20) {
                        char esc[8];
                        snprintf(esc, sizeof(esc), "\\u%04x", *p);
                        sb_append(sb, esc);
                    } else {
                        sb_append_c(sb, (char)*p);
                    }
                    break;
            }
        }
    }
    sb_append_c(sb, '"');
}

/* ==================== Minimal SHA-256 ==================== */

static const uint32_t K256[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};

static inline uint32_t ror32(uint32_t x, unsigned n) { return (x >> n) | (x << (32 - n)); }

static void sha256_hex16(const uint8_t *data, size_t len, char out[17]) {
    uint32_t h[8] = {
        0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
        0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19
    };
    size_t padded = ((len + 9 + 63) / 64) * 64;
    uint8_t *buf = calloc(1, padded);
    if (!buf) { strcpy(out, "0000000000000000"); return; }
    memcpy(buf, data, len);
    buf[len] = 0x80;
    uint64_t bitlen = (uint64_t)len * 8ULL;
    for (int i = 0; i < 8; i++)
        buf[padded - 1 - i] = (uint8_t)(bitlen >> (i * 8));

    for (size_t off = 0; off < padded; off += 64) {
        uint32_t w[64];
        for (int i = 0; i < 16; i++)
            w[i] = ((uint32_t)buf[off + i*4] << 24) | ((uint32_t)buf[off + i*4 + 1] << 16) |
                   ((uint32_t)buf[off + i*4 + 2] << 8) | (uint32_t)buf[off + i*4 + 3];
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = ror32(w[i-15], 7) ^ ror32(w[i-15], 18) ^ (w[i-15] >> 3);
            uint32_t s1 = ror32(w[i-2], 17) ^ ror32(w[i-2], 19) ^ (w[i-2] >> 10);
            w[i] = w[i-16] + s0 + w[i-7] + s1;
        }
        uint32_t a=h[0], b=h[1], c=h[2], d=h[3], e=h[4], f=h[5], g=h[6], hh=h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t S1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t t1 = hh + S1 + ch + K256[i] + w[i];
            uint32_t S0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + maj;
            hh=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
        }
        h[0]+=a; h[1]+=b; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
    }
    free(buf);
    snprintf(out, 17, "%08x%08x", h[0], h[1]);
}

/* ==================== Minimal JSON Parser ==================== */

typedef enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ } jtype_t;

typedef struct jval {
    jtype_t type;
    bool    bval;
    double  nval;
    char   *sval;
    struct jval **items;
    char        **keys;
    size_t        len;
    size_t        cap;
} jval_t;

static void jval_free(jval_t *v) {
    if (!v) return;
    free(v->sval);
    if (v->keys) {
        for (size_t i = 0; i < v->len; i++) free(v->keys[i]);
        free(v->keys);
    }
    if (v->items) {
        for (size_t i = 0; i < v->len; i++) jval_free(v->items[i]);
        free(v->items);
    }
    free(v);
}

static const char *j_skip(const char *p) {
    while (*p && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    return p;
}

static void append_utf8(sbuf_t *sb, uint32_t cp) {
    if (cp < 0x80) {
        sb_append_c(sb, (char)cp);
    } else if (cp < 0x800) {
        sb_append_c(sb, (char)(0xC0 | (cp >> 6)));
        sb_append_c(sb, (char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        sb_append_c(sb, (char)(0xE0 | (cp >> 12)));
        sb_append_c(sb, (char)(0x80 | ((cp >> 6) & 0x3F)));
        sb_append_c(sb, (char)(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        sb_append_c(sb, (char)(0xF0 | (cp >> 18)));
        sb_append_c(sb, (char)(0x80 | ((cp >> 12) & 0x3F)));
        sb_append_c(sb, (char)(0x80 | ((cp >> 6) & 0x3F)));
        sb_append_c(sb, (char)(0x80 | (cp & 0x3F)));
    }
}

static int hex4(const char *p, uint32_t *out) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (uint32_t)(c - 'A' + 10);
        else return -1;
    }
    *out = v;
    return 0;
}

static char *j_parse_str(const char **pp) {
    const char *p = *pp;
    if (*p != '"') return NULL;
    p++;
    sbuf_t sb;
    sb_init(&sb, 64);
    while (*p && *p != '"') {
        if (*p == '\\') {
            p++;
            switch (*p) {
                case '"':  sb_append_c(&sb, '"');  p++; break;
                case '\\': sb_append_c(&sb, '\\'); p++; break;
                case '/':  sb_append_c(&sb, '/');  p++; break;
                case 'b':  sb_append_c(&sb, '\b'); p++; break;
                case 'f':  sb_append_c(&sb, '\f'); p++; break;
                case 'n':  sb_append_c(&sb, '\n'); p++; break;
                case 'r':  sb_append_c(&sb, '\r'); p++; break;
                case 't':  sb_append_c(&sb, '\t'); p++; break;
                case 'u': {
                    uint32_t cp = 0;
                    if (hex4(p + 1, &cp) == 0) {
                        p += 5;
                        if (cp >= 0xD800 && cp <= 0xDBFF && p[0] == '\\' && p[1] == 'u') {
                            uint32_t lo = 0;
                            if (hex4(p + 2, &lo) == 0 && lo >= 0xDC00 && lo <= 0xDFFF) {
                                cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                                p += 6;
                            }
                        }
                        append_utf8(&sb, cp);
                    } else {
                        p++;
                    }
                    break;
                }
                default:
                    if (*p) { sb_append_c(&sb, *p); p++; }
                    break;
            }
        } else {
            sb_append_c(&sb, *p++);
        }
    }
    if (*p != '"') { sb_free(&sb); return NULL; }
    *pp = p + 1;
    return sb.data;
}

static jval_t *j_parse_val(const char **pp);

static jval_t *j_parse_arr(const char **pp) {
    const char *p = *pp + 1;
    jval_t *v = calloc(1, sizeof(jval_t));
    v->type = J_ARR;
    p = j_skip(p);
    if (*p == ']') { *pp = p + 1; return v; }
    while (*p) {
        p = j_skip(p);
        jval_t *el = j_parse_val(&p);
        if (!el) { jval_free(v); return NULL; }
        if (v->len == v->cap) {
            v->cap = v->cap ? v->cap * 2 : 8;
            v->items = realloc(v->items, v->cap * sizeof(jval_t *));
        }
        v->items[v->len++] = el;
        p = j_skip(p);
        if (*p == ',') { p++; continue; }
        if (*p == ']') { *pp = p + 1; return v; }
        break;
    }
    jval_free(v);
    return NULL;
}

static jval_t *j_parse_obj(const char **pp) {
    const char *p = *pp + 1;
    jval_t *v = calloc(1, sizeof(jval_t));
    v->type = J_OBJ;
    p = j_skip(p);
    if (*p == '}') { *pp = p + 1; return v; }
    while (*p) {
        p = j_skip(p);
        char *k = j_parse_str(&p);
        if (!k) { jval_free(v); return NULL; }
        p = j_skip(p);
        if (*p != ':') { free(k); jval_free(v); return NULL; }
        p = j_skip(p + 1);
        jval_t *el = j_parse_val(&p);
        if (!el) { free(k); jval_free(v); return NULL; }
        if (v->len == v->cap) {
            v->cap = v->cap ? v->cap * 2 : 8;
            v->keys  = realloc(v->keys,  v->cap * sizeof(char *));
            v->items = realloc(v->items, v->cap * sizeof(jval_t *));
        }
        v->keys[v->len]  = k;
        v->items[v->len] = el;
        v->len++;
        p = j_skip(p);
        if (*p == ',') { p++; continue; }
        if (*p == '}') { *pp = p + 1; return v; }
        break;
    }
    jval_free(v);
    return NULL;
}

static jval_t *j_parse_val(const char **pp) {
    const char *p = j_skip(*pp);
    if (*p == '"') {
        char *s = j_parse_str(&p);
        if (!s) return NULL;
        jval_t *v = calloc(1, sizeof(jval_t));
        v->type = J_STR;
        v->sval = s;
        *pp = p;
        return v;
    }
    if (*p == '[') { *pp = p; return j_parse_arr(pp); }
    if (*p == '{') { *pp = p; return j_parse_obj(pp); }
    if (strncmp(p, "true", 4) == 0) {
        jval_t *v = calloc(1, sizeof(jval_t));
        v->type = J_BOOL; v->bval = true; *pp = p + 4; return v;
    }
    if (strncmp(p, "false", 5) == 0) {
        jval_t *v = calloc(1, sizeof(jval_t));
        v->type = J_BOOL; v->bval = false; *pp = p + 5; return v;
    }
    if (strncmp(p, "null", 4) == 0) {
        jval_t *v = calloc(1, sizeof(jval_t));
        v->type = J_NULL; *pp = p + 4; return v;
    }
    if (*p == '-' || isdigit((unsigned char)*p)) {
        char *end = NULL;
        double d = strtod(p, &end);
        if (end == p) return NULL;
        jval_t *v = calloc(1, sizeof(jval_t));
        v->type = J_NUM; v->nval = d; *pp = end; return v;
    }
    return NULL;
}

static jval_t *j_parse(const char *txt) {
    if (!txt) return NULL;
    const char *p = txt;
    return j_parse_val(&p);
}

static jval_t *j_get(const jval_t *obj, const char *key) {
    if (!obj || obj->type != J_OBJ) return NULL;
    for (size_t i = 0; i < obj->len; i++) {
        if (strcmp(obj->keys[i], key) == 0) return obj->items[i];
    }
    return NULL;
}

static const char *j_get_str(const jval_t *obj, const char *key, const char *def) {
    jval_t *v = j_get(obj, key);
    if (v && v->type == J_STR && v->sval) return v->sval;
    return def;
}

/* ==================== Subprocess Helper ==================== */

static int run_cmd(char *const argv[], const char *stdin_data, int timeout_sec, sbuf_t *out, sbuf_t *err) {
    int in_p[2] = {-1, -1}, out_p[2] = {-1, -1}, err_p[2] = {-1, -1};
    if (stdin_data && pipe(in_p) < 0) return -1;
    if (out && pipe(out_p) < 0) return -1;
    if (err && pipe(err_p) < 0) return -1;

    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        if (stdin_data) { dup2(in_p[0], STDIN_FILENO); close(in_p[0]); close(in_p[1]); }
        else { int dn = open("/dev/null", O_RDONLY); if (dn >= 0) { dup2(dn, STDIN_FILENO); close(dn); } }
        if (out) { dup2(out_p[1], STDOUT_FILENO); close(out_p[0]); close(out_p[1]); }
        if (err) { dup2(err_p[1], STDERR_FILENO); close(err_p[0]); close(err_p[1]); }
        execvp(argv[0], argv);
        _exit(127);
    }

    if (stdin_data) {
        close(in_p[0]);
        size_t len = strlen(stdin_data), off = 0;
        while (off < len) {
            ssize_t w = write(in_p[1], stdin_data + off, len - off);
            if (w <= 0) break;
            off += (size_t)w;
        }
        close(in_p[1]);
    }
    if (out) { close(out_p[1]); fcntl(out_p[0], F_SETFL, O_NONBLOCK); }
    if (err) { close(err_p[1]); fcntl(err_p[0], F_SETFL, O_NONBLOCK); }

    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    bool out_open = (out != NULL), err_open = (err != NULL);
    int timed_out = 0;

    while (out_open || err_open) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long elapsed_ms = (now.tv_sec - start.tv_sec) * 1000L + (now.tv_nsec - start.tv_nsec) / 1000000L;
        long remain_ms = (long)timeout_sec * 1000L - elapsed_ms;
        if (remain_ms <= 0) {
            timed_out = 1;
            kill(pid, SIGKILL);
            break;
        }
        struct pollfd fds[2];
        int nfds = 0, idx_o = -1, idx_e = -1;
        if (out_open) { idx_o = nfds; fds[nfds].fd = out_p[0]; fds[nfds].events = POLLIN; nfds++; }
        if (err_open) { idx_e = nfds; fds[nfds].fd = err_p[0]; fds[nfds].events = POLLIN; nfds++; }

        int pr = poll(fds, nfds, (int)(remain_ms > 500 ? 500 : remain_ms));
        if (pr <= 0) continue;
        char buf[4096];
        if (idx_o >= 0 && (fds[idx_o].revents & (POLLIN | POLLHUP))) {
            ssize_t n = read(out_p[0], buf, sizeof(buf));
            if (n > 0) sb_append_n(out, buf, (size_t)n);
            else if (n == 0 || (n < 0 && errno != EAGAIN)) { close(out_p[0]); out_open = false; }
        }
        if (idx_e >= 0 && (fds[idx_e].revents & (POLLIN | POLLHUP))) {
            ssize_t n = read(err_p[0], buf, sizeof(buf));
            if (n > 0) sb_append_n(err, buf, (size_t)n);
            else if (n == 0 || (n < 0 && errno != EAGAIN)) { close(err_p[0]); err_open = false; }
        }
    }
    if (out_open) close(out_p[0]);
    if (err_open) close(err_p[0]);

    int status = 0;
    waitpid(pid, &status, 0);
    if (timed_out) return -2;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void spawn_feedback(const char *kind) {
    pid_t p = fork();
    if (p == 0) {
        if (fork() == 0) {
            int dn = open("/dev/null", O_RDWR);
            if (dn >= 0) { dup2(dn, 0); dup2(dn, 1); dup2(dn, 2); close(dn); }
            execl(FEEDBACK_BIN, FEEDBACK_BIN, kind, (char *)NULL);
            _exit(0);
        }
        _exit(0);
    }
    if (p > 0) waitpid(p, NULL, 0);
}

/* ==================== Config & Webhook ==================== */

static void trim_inplace(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n-1] == '\n' || s[n-1] == '\r' || s[n-1] == ' ' || s[n-1] == '\t')) s[--n] = '\0';
}

static void load_config(void) {
    const char *e_poll = getenv("NX_SMS_POLL_INTERVAL");
    if (e_poll && atoi(e_poll) > 0) g_poll_interval = atoi(e_poll);
    const char *e_del = getenv("NX_SMS_DELETE_AFTER_FORWARD");
    if (e_del && strcmp(e_del, "0") == 0) g_delete_after_forward = false;
    const char *e_kw = getenv("NX_SMS_KEYWORD");
    if (e_kw && e_kw[0]) snprintf(g_keyword, sizeof(g_keyword), "%s", e_kw);
    const char *e_wh = getenv("FEISHU_WEBHOOK_URL");
    if (e_wh && e_wh[0]) snprintf(g_webhook_conf, sizeof(g_webhook_conf), "%s", e_wh);

    FILE *f = fopen(CONF_FILE, "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        trim_inplace(line);
        if (!line[0] || line[0] == '#') continue;
        if (strncmp(line, "KEYWORD=", 8) == 0 && !g_keyword[0])
            snprintf(g_keyword, sizeof(g_keyword), "%.127s", line + 8);
        else if (strncmp(line, "FEISHU_WEBHOOK_URL=", 19) == 0 && !g_webhook_conf[0])
            snprintf(g_webhook_conf, sizeof(g_webhook_conf), "%s", line + 19);
        else if (strncmp(line, "POLL_INTERVAL=", 14) == 0 && atoi(line + 14) > 0)
            g_poll_interval = atoi(line + 14);
    }
    fclose(f);
}

static bool load_webhook(char *out, size_t sz) {
    const char *env = getenv("FEISHU_WEBHOOK_URL");
    if (env && env[0]) { snprintf(out, sz, "%s", env); return true; }
    if (g_webhook_conf[0]) { snprintf(out, sz, "%s", g_webhook_conf); return true; }

    const char *py = getenv("NX_SMS_FEISHU_PY");
    if (!py || !py[0]) py = DEFAULT_FSH_PY;
    FILE *f = fopen(py, "r");
    if (!f) return false;
    char line[1024];
    bool found = false;
    while (fgets(line, sizeof(line), f)) {
        char *w = strstr(line, "WEBHOOK_URL");
        if (!w) continue;
        char *h = strstr(w, "https://");
        if (!h) continue;
        char *end = h;
        while (*end && *end != '"' && *end != '\'' && *end != '\n' && *end != '\r' && *end != ' ') end++;
        size_t n = (size_t)(end - h);
        if (n > 8 && n < sz) {
            memcpy(out, h, n);
            out[n] = '\0';
            found = true;
            break;
        }
    }
    fclose(f);
    return found;
}

/* ==================== OTP Extractor ==================== */

static bool contains_ci(const char *hay, const char *needle) {
    return strcasestr(hay, needle) != NULL;
}

static void extract_otp(const char *text, char out[16]) {
    out[0] = '\0';
    if (!text || !text[0]) return;
    static const char *kw[] = {
        "验证码", "校验码", "动态码", "确认码", "安全码",
        "code", "otp", "pin", "verification", NULL
    };
    bool hit = false;
    for (int i = 0; kw[i]; i++) {
        if (contains_ci(text, kw[i])) { hit = true; break; }
    }
    if (!hit) return;

    const char *p = text;
    while (*p) {
        if (isdigit((unsigned char)*p)) {
            const char *s = p;
            while (isdigit((unsigned char)*p)) p++;
            size_t len = (size_t)(p - s);
            if (len >= 4 && len <= 8) {
                memcpy(out, s, len);
                out[len] = '\0';
                return;
            }
        } else {
            p++;
        }
    }
}

/* ==================== Feishu Interactive Card ==================== */

static bool send_feishu_card(const char *title, const char *md_content, const char *color, char *info, size_t info_sz) {
    char url[512];
    if (!load_webhook(url, sizeof(url))) {
        snprintf(info, info_sz, "webhook not found");
        return false;
    }
    char ts[32];
    now_str(ts, sizeof(ts));

    char full_title[512];
    if (g_keyword[0])
        snprintf(full_title, sizeof(full_title), "【%s】%s", g_keyword, title);
    else
        snprintf(full_title, sizeof(full_title), "%s", title);

    char note[256];
    snprintf(note, sizeof(note), "红魔 8 Pro (NX729J) 5G 通信中心 • %s", ts);

    sbuf_t payload;
    sb_init(&payload, 1024);
    sb_append(&payload, "{\"msg_type\":\"interactive\",\"card\":{\"config\":{\"wide_screen_mode\":true},\"header\":{\"title\":{\"tag\":\"plain_text\",\"content\":");
    sb_append_json_str(&payload, full_title);
    sb_append(&payload, "},\"template\":");
    sb_append_json_str(&payload, color ? color : "blue");
    sb_append(&payload, "},\"elements\":[{\"tag\":\"div\",\"text\":{\"tag\":\"lark_md\",\"content\":");
    sb_append_json_str(&payload, md_content);
    sb_append(&payload, "}},{\"tag\":\"note\",\"elements\":[{\"tag\":\"plain_text\",\"content\":");
    sb_append_json_str(&payload, note);
    sb_append(&payload, "}]}]}}");

    sbuf_t out, err;
    sb_init(&out, 256);
    sb_init(&err, 256);
    char *argv[] = {
        "curl", "-sS", "--max-time", "10",
        "-H", "Content-Type: application/json",
        "-w", "\n%{http_code}",
        "--data-binary", "@-",
        url, NULL
    };
    int rc = run_cmd(argv, payload.data, 15, &out, &err);
    sb_free(&payload);

    bool ok = false;
    if (rc != 0) {
        snprintf(info, info_sz, "curl rc=%d: %.180s", rc, err.data ? err.data : "");
    } else {
        char *nl = out.data ? strrchr(out.data, '\n') : NULL;
        int http_code = 0;
        if (nl) {
            http_code = atoi(nl + 1);
            *nl = '\0';
        }
        if (http_code >= 200 && http_code < 300) {
            jval_t *resp = j_parse(out.data);
            int api_err = 0;
            if (resp && resp->type == J_OBJ) {
                jval_t *c1 = j_get(resp, "code");
                jval_t *c2 = j_get(resp, "StatusCode");
                if ((c1 && c1->type == J_NUM && (int)c1->nval != 0) ||
                    (c2 && c2->type == J_NUM && (int)c2->nval != 0)) {
                    api_err = 1;
                }
            }
            jval_free(resp);
            if (api_err) {
                snprintf(info, info_sz, "Feishu API error: %.180s", out.data);
            } else {
                snprintf(info, info_sz, "HTTP %d", http_code);
                ok = true;
            }
        } else {
            snprintf(info, info_sz, "HTTP %d: %.180s", http_code, out.data ? out.data : "");
        }
    }
    sb_free(&out);
    sb_free(&err);
    return ok;
}

/* ==================== History & Runtime State ==================== */

typedef struct {
    char id[24];
    char number[64];
    char timestamp[64];
    char received_at[32];
    char otp[16];
    char *text;
} msg_rec_t;

typedef struct {
    char id[24];
    char number[64];
    char sent_at[32];
    char status[32];
    char *text;
} sent_rec_t;

typedef struct {
    char path[128];
    char number[64];
    char state[32];
    char time_s[32];
} call_rec_t;

typedef struct {
    char       seen[MAX_SEEN][24];
    size_t     seen_n;
    msg_rec_t  messages[MAX_MESSAGES];
    size_t     messages_n;
    sent_rec_t sent[MAX_SENT];
    size_t     sent_n;
    call_rec_t calls[MAX_CALLS];
    size_t     calls_n;
    char       seen_calls[MAX_SEEN_CALLS][128];
    size_t     seen_calls_n;
} history_t;

static void history_free(history_t *h) {
    for (size_t i = 0; i < h->messages_n; i++) free(h->messages[i].text);
    for (size_t i = 0; i < h->sent_n; i++) free(h->sent[i].text);
    memset(h, 0, sizeof(*h));
}

static bool seen_has(const history_t *h, const char *fp) {
    for (size_t i = 0; i < h->seen_n; i++)
        if (strcmp(h->seen[i], fp) == 0) return true;
    return false;
}

static void seen_add(history_t *h, const char *fp) {
    if (seen_has(h, fp)) return;
    if (h->seen_n >= MAX_SEEN) {
        memmove(h->seen[0], h->seen[1], (MAX_SEEN - 1) * sizeof(h->seen[0]));
        h->seen_n = MAX_SEEN - 1;
    }
    snprintf(h->seen[h->seen_n++], sizeof(h->seen[0]), "%s", fp);
}

static bool seen_calls_has(const history_t *h, const char *cp) {
    for (size_t i = 0; i < h->seen_calls_n; i++)
        if (strcmp(h->seen_calls[i], cp) == 0) return true;
    return false;
}

static void seen_calls_add(history_t *h, const char *cp) {
    if (seen_calls_has(h, cp)) return;
    if (h->seen_calls_n >= MAX_SEEN_CALLS) {
        memmove(h->seen_calls[0], h->seen_calls[1], (MAX_SEEN_CALLS - 1) * sizeof(h->seen_calls[0]));
        h->seen_calls_n = MAX_SEEN_CALLS - 1;
    }
    snprintf(h->seen_calls[h->seen_calls_n++], sizeof(h->seen_calls[0]), "%s", cp);
}

static void msg_prepend(history_t *h, const msg_rec_t *m) {
    if (h->messages_n >= MAX_MESSAGES) {
        free(h->messages[MAX_MESSAGES - 1].text);
        h->messages_n = MAX_MESSAGES - 1;
    }
    if (h->messages_n > 0)
        memmove(&h->messages[1], &h->messages[0], h->messages_n * sizeof(msg_rec_t));
    h->messages[0] = *m;
    h->messages_n++;
}

static void sent_prepend(history_t *h, const sent_rec_t *s) {
    if (h->sent_n >= MAX_SENT) {
        free(h->sent[MAX_SENT - 1].text);
        h->sent_n = MAX_SENT - 1;
    }
    if (h->sent_n > 0)
        memmove(&h->sent[1], &h->sent[0], h->sent_n * sizeof(sent_rec_t));
    h->sent[0] = *s;
    h->sent_n++;
}

static void call_prepend(history_t *h, const call_rec_t *c) {
    if (h->calls_n >= MAX_CALLS) h->calls_n = MAX_CALLS - 1;
    if (h->calls_n > 0)
        memmove(&h->calls[1], &h->calls[0], h->calls_n * sizeof(call_rec_t));
    h->calls[0] = *c;
    h->calls_n++;
}

static char *read_file_all(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz < 0 || sz > 8 * 1024 * 1024) { fclose(f); return NULL; }
    fseek(f, 0, SEEK_SET);
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t n = fread(buf, 1, (size_t)sz, f);
    buf[n] = '\0';
    fclose(f);
    return buf;
}

static void load_history(history_t *h) {
    memset(h, 0, sizeof(*h));
    char *raw = read_file_all(HISTORY_FILE);
    if (!raw) return;
    jval_t *root = j_parse(raw);
    free(raw);
    if (!root || root->type != J_OBJ) { jval_free(root); return; }

    jval_t *arr = j_get(root, "seen");
    if (arr && arr->type == J_ARR) {
        size_t start = arr->len > MAX_SEEN ? arr->len - MAX_SEEN : 0;
        for (size_t i = start; i < arr->len; i++)
            if (arr->items[i]->type == J_STR) seen_add(h, arr->items[i]->sval);
    }
    arr = j_get(root, "seen_calls");
    if (arr && arr->type == J_ARR) {
        size_t start = arr->len > MAX_SEEN_CALLS ? arr->len - MAX_SEEN_CALLS : 0;
        for (size_t i = start; i < arr->len; i++)
            if (arr->items[i]->type == J_STR) seen_calls_add(h, arr->items[i]->sval);
    }
    arr = j_get(root, "messages");
    if (arr && arr->type == J_ARR) {
        for (size_t i = 0; i < arr->len && h->messages_n < MAX_MESSAGES; i++) {
            jval_t *o = arr->items[i];
            if (o->type != J_OBJ) continue;
            msg_rec_t *m = &h->messages[h->messages_n++];
            snprintf(m->id, sizeof(m->id), "%s", j_get_str(o, "id", ""));
            snprintf(m->number, sizeof(m->number), "%s", j_get_str(o, "number", ""));
            snprintf(m->timestamp, sizeof(m->timestamp), "%s", j_get_str(o, "timestamp", ""));
            snprintf(m->received_at, sizeof(m->received_at), "%s", j_get_str(o, "received_at", ""));
            snprintf(m->otp, sizeof(m->otp), "%s", j_get_str(o, "otp", ""));
            m->text = strdup(j_get_str(o, "text", ""));
        }
    }
    arr = j_get(root, "sent");
    if (arr && arr->type == J_ARR) {
        for (size_t i = 0; i < arr->len && h->sent_n < MAX_SENT; i++) {
            jval_t *o = arr->items[i];
            if (o->type != J_OBJ) continue;
            sent_rec_t *s = &h->sent[h->sent_n++];
            snprintf(s->id, sizeof(s->id), "%s", j_get_str(o, "id", ""));
            snprintf(s->number, sizeof(s->number), "%s", j_get_str(o, "number", ""));
            snprintf(s->sent_at, sizeof(s->sent_at), "%s", j_get_str(o, "sent_at", ""));
            snprintf(s->status, sizeof(s->status), "%s", j_get_str(o, "status", "sent"));
            s->text = strdup(j_get_str(o, "text", ""));
        }
    }
    arr = j_get(root, "calls");
    if (arr && arr->type == J_ARR) {
        for (size_t i = 0; i < arr->len && h->calls_n < MAX_CALLS; i++) {
            jval_t *o = arr->items[i];
            if (o->type != J_OBJ) continue;
            call_rec_t *c = &h->calls[h->calls_n++];
            snprintf(c->path, sizeof(c->path), "%s", j_get_str(o, "path", ""));
            snprintf(c->number, sizeof(c->number), "%s", j_get_str(o, "number", ""));
            snprintf(c->state, sizeof(c->state), "%s", j_get_str(o, "state", ""));
            snprintf(c->time_s, sizeof(c->time_s), "%s", j_get_str(o, "time", ""));
        }
    }
    jval_free(root);
}

static void append_messages_arr(sbuf_t *sb, const history_t *h, size_t max_n) {
    size_t n = h->messages_n < max_n ? h->messages_n : max_n;
    sb_append_c(sb, '[');
    for (size_t i = 0; i < n; i++) {
        if (i) sb_append_c(sb, ',');
        const msg_rec_t *m = &h->messages[i];
        sb_append(sb, "{\"id\":"); sb_append_json_str(sb, m->id);
        sb_append(sb, ",\"number\":"); sb_append_json_str(sb, m->number);
        sb_append(sb, ",\"timestamp\":"); sb_append_json_str(sb, m->timestamp);
        sb_append(sb, ",\"received_at\":"); sb_append_json_str(sb, m->received_at);
        sb_append(sb, ",\"otp\":"); sb_append_json_str(sb, m->otp);
        sb_append(sb, ",\"text\":"); sb_append_json_str(sb, m->text ? m->text : "");
        sb_append_c(sb, '}');
    }
    sb_append_c(sb, ']');
}

static void append_sent_arr(sbuf_t *sb, const history_t *h, size_t max_n) {
    size_t n = h->sent_n < max_n ? h->sent_n : max_n;
    sb_append_c(sb, '[');
    for (size_t i = 0; i < n; i++) {
        if (i) sb_append_c(sb, ',');
        const sent_rec_t *s = &h->sent[i];
        sb_append(sb, "{\"id\":"); sb_append_json_str(sb, s->id);
        sb_append(sb, ",\"number\":"); sb_append_json_str(sb, s->number);
        sb_append(sb, ",\"text\":"); sb_append_json_str(sb, s->text ? s->text : "");
        sb_append(sb, ",\"sent_at\":"); sb_append_json_str(sb, s->sent_at);
        sb_append(sb, ",\"status\":"); sb_append_json_str(sb, s->status);
        sb_append_c(sb, '}');
    }
    sb_append_c(sb, ']');
}

static void append_calls_arr(sbuf_t *sb, const history_t *h, size_t max_n) {
    size_t n = h->calls_n < max_n ? h->calls_n : max_n;
    sb_append_c(sb, '[');
    for (size_t i = 0; i < n; i++) {
        if (i) sb_append_c(sb, ',');
        const call_rec_t *c = &h->calls[i];
        sb_append(sb, "{\"path\":"); sb_append_json_str(sb, c->path);
        sb_append(sb, ",\"number\":"); sb_append_json_str(sb, c->number);
        sb_append(sb, ",\"state\":"); sb_append_json_str(sb, c->state);
        sb_append(sb, ",\"time\":"); sb_append_json_str(sb, c->time_s);
        sb_append_c(sb, '}');
    }
    sb_append_c(sb, ']');
}

static bool write_atomic(const char *path, const char *data, size_t len) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    bool ok = (fwrite(data, 1, len, f) == len);
    fclose(f);
    if (!ok) { unlink(tmp); return false; }
    return rename(tmp, path) == 0;
}

static void save_state(const history_t *h, const char *last_error, bool write_disk) {
    if (write_disk) {
        mkdir(STATE_DIR, 0755);
        sbuf_t hs;
        sb_init(&hs, 4096);
        sb_append(&hs, "{\"seen\":[");
        for (size_t i = 0; i < h->seen_n; i++) {
            if (i) sb_append_c(&hs, ',');
            sb_append_json_str(&hs, h->seen[i]);
        }
        sb_append(&hs, "],\"messages\":");
        append_messages_arr(&hs, h, MAX_MESSAGES);
        sb_append(&hs, ",\"sent\":");
        append_sent_arr(&hs, h, MAX_SENT);
        sb_append(&hs, ",\"calls\":");
        append_calls_arr(&hs, h, MAX_CALLS);
        sb_append(&hs, ",\"seen_calls\":[");
        for (size_t i = 0; i < h->seen_calls_n; i++) {
            if (i) sb_append_c(&hs, ',');
            sb_append_json_str(&hs, h->seen_calls[i]);
        }
        sb_append(&hs, "]}\n");
        if (!write_atomic(HISTORY_FILE, hs.data, hs.len))
            log_msg("save history error: %s", strerror(errno));
        sb_free(&hs);
    }

    char ts[32], hdr[256];
    now_str(ts, sizeof(ts));
    sbuf_t rs;
    sb_init(&rs, 2048);
    snprintf(hdr, sizeof(hdr),
        "{\"timestamp\":%ld,\"updated_at\":\"%s\",\"delete_after_forward\":%s,"
        "\"total_forwarded\":%zu,\"total_sent\":%zu,\"total_calls\":%zu,\"last_error\":",
        (long)time(NULL), ts, g_delete_after_forward ? "true" : "false",
        h->messages_n, h->sent_n, h->calls_n);
    sb_append(&rs, hdr);
    sb_append_json_str(&rs, last_error ? last_error : "");
    sb_append(&rs, ",\"recent\":");
    append_messages_arr(&rs, h, 10);
    sb_append(&rs, ",\"sent_recent\":");
    append_sent_arr(&rs, h, 10);
    sb_append(&rs, ",\"calls_recent\":");
    append_calls_arr(&rs, h, 10);
    sb_append(&rs, "}\n");
    write_atomic(RUN_FILE, rs.data, rs.len);
    sb_free(&rs);
}

/* ==================== ModemManager CLI Helpers ==================== */

static jval_t *mmcli_json(char *const argv[], char *err_out, size_t err_sz) {
    sbuf_t out, err;
    sb_init(&out, 1024);
    sb_init(&err, 256);
    int rc = run_cmd(argv, NULL, 10, &out, &err);
    jval_t *res = NULL;
    if (rc != 0) {
        const char *m = (err.len > 0 ? err.data : (out.len > 0 ? out.data : "mmcli failed"));
        snprintf(err_out, err_sz, "%.200s", m);
        trim_inplace(err_out);
    } else {
        res = j_parse(out.data);
        if (!res) snprintf(err_out, err_sz, "invalid json from mmcli");
        else err_out[0] = '\0';
    }
    sb_free(&out);
    sb_free(&err);
    return res;
}

static void delete_sms(const char *sms_path) {
    char arg[256];
    snprintf(arg, sizeof(arg), "--messaging-delete-sms=%s", sms_path);
    char *argv[] = {"mmcli", "-m", "any", arg, NULL};
    sbuf_t out, err;
    sb_init(&out, 64); sb_init(&err, 64);
    run_cmd(argv, NULL, 10, &out, &err);
    sb_free(&out); sb_free(&err);
}

/* ==================== Send SMS ==================== */

static bool send_sms(const char *number_in, const char *text_in, char *info, size_t info_sz) {
    char num[64];
    size_t ni = 0;
    for (const char *p = number_in ? number_in : ""; *p && ni < sizeof(num) - 1; p++) {
        if (*p == ' ' || *p == '\t' || *p == '-' || *p == '(' || *p == ')') continue;
        num[ni++] = *p;
    }
    num[ni] = '\0';
    bool valid = (ni >= 3 && ni <= 24);
    for (size_t i = 0; i < ni && valid; i++) {
        if (i == 0 && num[i] == '+') continue;
        if (!isdigit((unsigned char)num[i])) valid = false;
    }
    if (!valid) { snprintf(info, info_sz, "invalid phone number: %s", number_in ? number_in : ""); return false; }

    if (!text_in || !text_in[0]) { snprintf(info, info_sz, "empty message text"); return false; }
    size_t tlen = strlen(text_in);
    if (tlen > 3000) { snprintf(info, info_sz, "message too long"); return false; }

    char tmp_path[] = "/tmp/nxsms_XXXXXX";
    int fd = mkstemp(tmp_path);
    if (fd < 0) { snprintf(info, info_sz, "mkstemp failed"); return false; }
    ssize_t w = write(fd, text_in, tlen);
    close(fd);
    if (w != (ssize_t)tlen) { unlink(tmp_path); snprintf(info, info_sz, "write temp failed"); return false; }

    char arg_num[128], arg_txt[128];
    snprintf(arg_num, sizeof(arg_num), "--messaging-create-sms=number=%s", num);
    snprintf(arg_txt, sizeof(arg_txt), "--messaging-create-sms-with-text=%s", tmp_path);
    char *argv_c[] = {"mmcli", "-m", "any", arg_num, arg_txt, NULL};
    sbuf_t out, err;
    sb_init(&out, 256); sb_init(&err, 256);
    int rc = run_cmd(argv_c, NULL, 15, &out, &err);
    unlink(tmp_path);

    if (rc != 0) {
        snprintf(info, info_sz, "create failed: %.180s", err.len ? err.data : out.data);
        trim_inplace(info);
        sb_free(&out); sb_free(&err);
        return false;
    }
    char *p = strstr(out.data, "/org/freedesktop/ModemManager1/SMS/");
    if (!p) {
        snprintf(info, info_sz, "unexpected create output: %.180s", out.data);
        trim_inplace(info);
        sb_free(&out); sb_free(&err);
        return false;
    }
    char sms_path[128];
    size_t si = 0;
    while (p[si] && (isalnum((unsigned char)p[si]) || p[si] == '/') && si < sizeof(sms_path) - 1) {
        sms_path[si] = p[si];
        si++;
    }
    sms_path[si] = '\0';
    sb_free(&out); sb_free(&err);

    sb_init(&out, 256); sb_init(&err, 256);
    char *argv_s[] = {"mmcli", "-s", sms_path, "--send", NULL};
    rc = run_cmd(argv_s, NULL, 30, &out, &err);
    bool ok = (rc == 0);
    if (!ok) {
        snprintf(info, info_sz, "send failed: %.180s", err.len ? err.data : out.data);
        trim_inplace(info);
    } else {
        history_t h;
        load_history(&h);
        sbuf_t raw;
        sb_init(&raw, 256);
        char tbuf[32];
        snprintf(tbuf, sizeof(tbuf), "%ld", (long)time(NULL));
        sb_append(&raw, num); sb_append_c(&raw, '|'); sb_append(&raw, tbuf); sb_append_c(&raw, '|'); sb_append(&raw, text_in);
        sent_rec_t rec;
        memset(&rec, 0, sizeof(rec));
        sha256_hex16((const uint8_t *)raw.data, raw.len, rec.id);
        sb_free(&raw);
        snprintf(rec.number, sizeof(rec.number), "%s", num);
        now_str(rec.sent_at, sizeof(rec.sent_at));
        snprintf(rec.status, sizeof(rec.status), "sent");
        rec.text = strdup(text_in);
        sent_prepend(&h, &rec);
        save_state(&h, "", true);
        history_free(&h);
        log_msg("Sent SMS to %s via %s", num, sms_path);
        snprintf(info, info_sz, "sent via %s", sms_path);
    }
    sb_free(&out); sb_free(&err);
    delete_sms(sms_path);
    return ok;
}

/* ==================== Inbox & Calls Processing ==================== */

static bool process_calls(history_t *h) {
    char err[256];
    char *argv[] = {"mmcli", "-m", "any", "--voice-list-calls", "-J", NULL};
    jval_t *data = mmcli_json(argv, err, sizeof(err));
    if (!data) return false;
    jval_t *paths = j_get(data, "modem.voice.call");
    bool changed = false;
    if (paths && paths->type == J_ARR) {
        for (size_t i = 0; i < paths->len; i++) {
            if (paths->items[i]->type != J_STR) continue;
            const char *cp = paths->items[i]->sval;
            if (seen_calls_has(h, cp)) continue;

            char *cargv[] = {"mmcli", "-o", (char *)cp, "-J", NULL};
            jval_t *cdata = mmcli_json(cargv, err, sizeof(err));
            if (!cdata) continue;
            jval_t *props = j_get(j_get(cdata, "call"), "properties");
            const char *dir   = j_get_str(props, "direction", "");
            const char *state = j_get_str(props, "state", "");
            const char *num   = j_get_str(props, "number", "Unknown");
            if (!num[0]) num = "Unknown";

            if (strcasecmp(dir, "incoming") == 0 &&
                (strcasecmp(state, "ringing-in") == 0 || strcasecmp(state, "waiting") == 0 ||
                 strcasecmp(state, "active") == 0 || strcasecmp(state, "terminated") == 0)) {
                char ts[32], title[128], md[384], finfo[256];
                now_str(ts, sizeof(ts));
                snprintf(title, sizeof(title), "📞 5G 来电提醒 · %s", num);
                snprintf(md, sizeof(md), "**来电号码**：`%s`\n**状态**：`%s`\n**时间**：%s", num, state, ts);
                bool ok = send_feishu_card(title, md, "orange", finfo, sizeof(finfo));
                log_msg("Incoming call %s from %s (%s) -> Feishu ok=%d (%s)", cp, num, state, ok, finfo);
                spawn_feedback("call");
                seen_calls_add(h, cp);
                call_rec_t cr;
                snprintf(cr.path, sizeof(cr.path), "%s", cp);
                snprintf(cr.number, sizeof(cr.number), "%s", num);
                snprintf(cr.state, sizeof(cr.state), "%s", state);
                snprintf(cr.time_s, sizeof(cr.time_s), "%s", ts);
                call_prepend(h, &cr);
                changed = true;
            }
            jval_free(cdata);
        }
    }
    jval_free(data);
    return changed;
}

static bool process_inbox(history_t *h) {
    char err[256];
    char *argv[] = {"mmcli", "-m", "any", "--messaging-list-sms", "-J", NULL};
    jval_t *data = mmcli_json(argv, err, sizeof(err));
    if (!data) {
        log_msg("list_sms error: %s", err);
        save_state(h, err, false);
        return false;
    }

    bool has_receiving = false;
    bool disk_dirty = false;
    char last_err[256] = "";
    jval_t *paths = j_get(data, "modem.messaging.sms");

    if (paths && paths->type == J_ARR) {
        for (size_t i = 0; i < paths->len; i++) {
            if (paths->items[i]->type != J_STR) continue;
            const char *sp = paths->items[i]->sval;
            char *sargv[] = {"mmcli", "-s", (char *)sp, "-J", NULL};
            jval_t *sdata = mmcli_json(sargv, err, sizeof(err));
            if (!sdata) {
                log_msg("read_sms %s error: %s", sp, err);
                continue;
            }
            jval_t *sms = j_get(sdata, "sms");
            jval_t *content = j_get(sms, "content");
            jval_t *props = j_get(sms, "properties");

            const char *number = j_get_str(content, "number", "Unknown");
            if (!number[0]) number = "Unknown";
            const char *text   = j_get_str(content, "text", "");
            const char *dhex   = j_get_str(content, "data", "");
            const char *state  = j_get_str(props, "state", "");
            const char *pdu    = j_get_str(props, "pdu-type", "");
            const char *ts     = j_get_str(props, "timestamp", "");

            if (strcasecmp(state, "receiving") == 0) {
                has_receiving = true;
                log_msg("SMS %s still receiving (multipart), will retry shortly", sp);
                jval_free(sdata);
                continue;
            }
            if (strcasecmp(state, "received") != 0 && strcasecmp(pdu, "deliver") != 0) {
                jval_free(sdata);
                continue;
            }

            sbuf_t fp_in;
            sb_init(&fp_in, 256);
            sb_append(&fp_in, number); sb_append_c(&fp_in, '|');
            sb_append(&fp_in, ts);     sb_append_c(&fp_in, '|');
            sb_append(&fp_in, text);   sb_append_c(&fp_in, '|');
            sb_append(&fp_in, dhex);
            char fp[17];
            sha256_hex16((const uint8_t *)fp_in.data, fp_in.len, fp);
            sb_free(&fp_in);

            if (seen_has(h, fp)) {
                if (g_delete_after_forward) delete_sms(sp);
                jval_free(sdata);
                continue;
            }

            sbuf_t body;
            sb_init(&body, 256);
            if (text[0]) sb_append(&body, text);
            else if (dhex[0]) { sb_append(&body, "[二进制短信] "); sb_append(&body, dhex); }
            else sb_append(&body, "[空短信]");

            char otp[16];
            extract_otp(body.data, otp);
            char ts_now[32];
            now_str(ts_now, sizeof(ts_now));

            sbuf_t md;
            sb_init(&md, 512);
            sb_append(&md, "**发件人**：`"); sb_append(&md, number); sb_append(&md, "`\n**时间**：");
            sb_append(&md, ts[0] ? ts : ts_now);
            if (otp[0]) { sb_append(&md, "\n**提取验证码**：`"); sb_append(&md, otp); sb_append_c(&md, '`'); }
            sb_append(&md, "\n**内容**：\n");
            sb_append(&md, body.data);

            char title[128], finfo[256];
            snprintf(title, sizeof(title), "📩 收到新短信 · %s", number);
            bool ok = send_feishu_card(title, md.data, otp[0] ? "turquoise" : "blue", finfo, sizeof(finfo));
            sb_free(&md);

            if (ok) {
                log_msg("Forwarded SMS %s from %s (%s)", sp, number, finfo);
                spawn_feedback(otp[0] ? "otp" : "sms");
                seen_add(h, fp);
                msg_rec_t rec;
                memset(&rec, 0, sizeof(rec));
                snprintf(rec.id, sizeof(rec.id), "%s", fp);
                snprintf(rec.number, sizeof(rec.number), "%s", number);
                snprintf(rec.timestamp, sizeof(rec.timestamp), "%s", ts);
                snprintf(rec.received_at, sizeof(rec.received_at), "%s", ts_now);
                snprintf(rec.otp, sizeof(rec.otp), "%s", otp);
                rec.text = strdup(body.data);
                msg_prepend(h, &rec);
                if (g_delete_after_forward) delete_sms(sp);
                disk_dirty = true;
            } else {
                log_msg("Forward failed for %s: %s", sp, finfo);
                snprintf(last_err, sizeof(last_err), "%s", finfo);
            }
            sb_free(&body);
            jval_free(sdata);
        }
    }
    jval_free(data);

    if (process_calls(h)) disk_dirty = true;
    save_state(h, last_err, disk_dirty);
    return has_receiving;
}

/* ==================== D-Bus Watcher Thread ==================== */

static void *dbus_watcher_thread(void *arg) {
    (void)arg;
    while (g_running) {
        int pfd[2];
        if (pipe(pfd) < 0) { sleep(5); continue; }
        pid_t pid = fork();
        if (pid == 0) {
            dup2(pfd[1], STDOUT_FILENO);
            int dn = open("/dev/null", O_RDWR);
            if (dn >= 0) { dup2(dn, STDIN_FILENO); dup2(dn, STDERR_FILENO); close(dn); }
            close(pfd[0]); close(pfd[1]);
            execlp("dbus-monitor", "dbus-monitor", "--system",
                   "type='signal',interface='org.freedesktop.ModemManager1.Modem.Messaging',member='Added'",
                   "type='signal',interface='org.freedesktop.ModemManager1.Modem.Voice',member='CallAdded'",
                   (char *)NULL);
            _exit(127);
        }
        close(pfd[1]);
        log_msg("D-Bus Messaging.Added + Voice.CallAdded watcher started");
        FILE *f = fdopen(pfd[0], "r");
        if (f) {
            char line[512];
            while (g_running && fgets(line, sizeof(line), f)) {
                if (strstr(line, "member=Added") || strstr(line, "member=CallAdded") ||
                    strstr(line, "/org/freedesktop/ModemManager1/SMS/") ||
                    strstr(line, "/org/freedesktop/ModemManager1/Call/")) {
                    wake_main();
                }
            }
            fclose(f);
        } else {
            close(pfd[0]);
        }
        if (pid > 0) {
            kill(pid, SIGTERM);
            waitpid(pid, NULL, 0);
        }
        if (g_running) sleep(5);
    }
    return NULL;
}

/* ==================== Main ==================== */

int main(int argc, char **argv) {
    load_config();

    if (argc >= 4 && strcmp(argv[1], "--send") == 0) {
        char info[256];
        bool ok = send_sms(argv[2], argv[3], info, sizeof(info));
        sbuf_t out;
        sb_init(&out, 256);
        sb_append(&out, ok ? "{\"ok\": true, \"detail\": " : "{\"ok\": false, \"detail\": ");
        sb_append_json_str(&out, info);
        sb_append(&out, "}\n");
        fputs(out.data, stdout);
        sb_free(&out);
        return ok ? 0 : 1;
    }

    if (argc >= 2 && strcmp(argv[1], "--test") == 0) {
        char info[256];
        bool ok = send_feishu_card(
            "📱 短信转发测试 · NX729J",
            "**发件人**：`nx-smsd (C) 自检`\n**状态**：5G 双向短信与来电监听已就绪。",
            "green", info, sizeof(info));
        sbuf_t out;
        sb_init(&out, 256);
        sb_append(&out, ok ? "{\"ok\": true, \"detail\": " : "{\"ok\": false, \"detail\": ");
        sb_append_json_str(&out, info);
        sb_append(&out, "}\n");
        fputs(out.data, stdout);
        sb_free(&out);
        return ok ? 0 : 1;
    }

    history_t h;
    load_history(&h);

    if (argc >= 2 && strcmp(argv[1], "--once") == 0) {
        process_inbox(&h);
        history_free(&h);
        return 0;
    }

    if (pipe(g_wake_pipe) == 0) {
        fcntl(g_wake_pipe[0], F_SETFL, O_NONBLOCK);
        fcntl(g_wake_pipe[1], F_SETFL, O_NONBLOCK);
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_sig;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    pthread_t wt;
    pthread_create(&wt, NULL, dbus_watcher_thread, NULL);

    log_msg("nx-smsd (C) started (poll=%ds, delete_after_forward=%d)", g_poll_interval, g_delete_after_forward);

    while (g_running) {
        bool has_recv = process_inbox(&h);
        int wait_ms = (has_recv ? 3 : g_poll_interval) * 1000;
        struct pollfd pfd = { .fd = g_wake_pipe[0], .events = POLLIN };
        int pr = poll(&pfd, 1, wait_ms);
        if (pr > 0) {
            char drain[64];
            while (read(g_wake_pipe[0], drain, sizeof(drain)) > 0) {}
        }
    }

    log_msg("nx-smsd (C) stopped");
    pthread_cancel(wt);
    pthread_join(wt, NULL);
    history_free(&h);
    return 0;
}
