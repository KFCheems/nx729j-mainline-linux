/*
 * nx-miniweb.c — Ultra-lightweight Pure-C Multi-Port Utility Server
 * Combines:
 *   1. APK & Client Download Server (:8080) — serves ~/apk/ & ~/magpie-client/
 *   2. Sentinel Watchdog & WOL Control Center (:8088) — TCP health monitor,
 *      WOL magic packet broadcaster, /aria static page, /api/status, Feishu alerts
 *
 * Compile:
 *   gcc -O2 -Wall -Wextra -o nx-miniweb nx-miniweb.c -lpthread && strip nx-miniweb
 */

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CONF_FILE      "/etc/nx-miniweb.conf"
#define APK_ROOT       "/home/ai/apk"
#define MAGPIE_ROOT    "/home/ai/magpie-client"
#define ARIA_HTML      "/home/ai/Transfer/aria.html"
#define MAX_TARGETS    32

typedef struct {
    char id[48];
    char name[96];
    char host[128];
    int  port;
    bool critical;
    bool socket_unit; /* if true, probe via systemctl is-active instead of waking socket */
    char unit_name[64];

    char status[16];
    int  fail_count;
    int  latency_ms;
    char last_check[16];
} target_t;

static volatile sig_atomic_t g_running = 1;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static target_t g_targets[MAX_TARGETS];
static int g_ntargets = 0;

static char g_webhook[512] = "";
static char g_keyword[128] = "";
static char g_pc_mac[32]   = "";
static char g_pc_ip[64]    = "";
static char g_bcast_ip[64] = "255.255.255.255";
static int  g_apk_port     = 8080;
static int  g_sent_port    = 8088;

static void handle_sig(int s) { (void)s; g_running = 0; }

/* ==================== Helpers ==================== */

static void trim(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n-1] == '\n' || s[n-1] == '\r' || s[n-1] == ' ' || s[n-1] == '\t')) s[--n] = '\0';
}

static void json_escape(FILE *f, const char *s) {
    fputc('"', f);
    for (const unsigned char *p = (const unsigned char *)s; p && *p; p++) {
        switch (*p) {
            case '"':  fputs("\\\"", f); break;
            case '\\': fputs("\\\\", f); break;
            case '\n': fputs("\\n", f);  break;
            case '\r': fputs("\\r", f);  break;
            case '\t': fputs("\\t", f);  break;
            default:
                if (*p < 0x20) fprintf(f, "\\u%04x", *p);
                else fputc(*p, f);
        }
    }
    fputc('"', f);
}

static void url_decode(const char *src, char *dst, size_t dst_sz) {
    size_t di = 0;
    for (size_t i = 0; src[i] && di + 1 < dst_sz; i++) {
        if (src[i] == '%' && isxdigit((unsigned char)src[i+1]) && isxdigit((unsigned char)src[i+2])) {
            char hex[3] = { src[i+1], src[i+2], 0 };
            dst[di++] = (char)strtol(hex, NULL, 16);
            i += 2;
        } else if (src[i] == '+') {
            dst[di++] = ' ';
        } else {
            dst[di++] = src[i];
        }
    }
    dst[di] = '\0';
}

static void url_encode(const char *src, char *dst, size_t dst_sz) {
    static const char hx[] = "0123456789ABCDEF";
    size_t di = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p && di + 4 < dst_sz; p++) {
        if (isalnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == '~') {
            dst[di++] = (char)*p;
        } else {
            dst[di++] = '%';
            dst[di++] = hx[*p >> 4];
            dst[di++] = hx[*p & 15];
        }
    }
    dst[di] = '\0';
}

static void human_size(off_t n, char *buf, size_t sz) {
    const char *u[] = {"B", "KB", "MB", "GB", "TB"};
    double v = (double)n;
    int i = 0;
    while (v >= 1024.0 && i < 4) { v /= 1024.0; i++; }
    if (i == 0) snprintf(buf, sz, "%.0f %s", v, u[i]);
    else snprintf(buf, sz, "%.1f %s", v, u[i]);
}

static void load_config(void) {
    FILE *f = fopen(CONF_FILE, "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        trim(line);
        if (!line[0] || line[0] == '#') continue;
        if (strncmp(line, "WEBHOOK_URL=", 12) == 0) snprintf(g_webhook, sizeof(g_webhook), "%.511s", line + 12);
        else if (strncmp(line, "KEYWORD=", 8) == 0) snprintf(g_keyword, sizeof(g_keyword), "%.127s", line + 8);
        else if (strncmp(line, "PC_MAC=", 7) == 0) snprintf(g_pc_mac, sizeof(g_pc_mac), "%.31s", line + 7);
        else if (strncmp(line, "PC_IP=", 6) == 0) snprintf(g_pc_ip, sizeof(g_pc_ip), "%.63s", line + 6);
        else if (strncmp(line, "BCAST_IP=", 9) == 0) snprintf(g_bcast_ip, sizeof(g_bcast_ip), "%.63s", line + 9);
        else if (strncmp(line, "APK_PORT=", 9) == 0) g_apk_port = atoi(line + 9);
        else if (strncmp(line, "SENTINEL_PORT=", 14) == 0) g_sent_port = atoi(line + 14);
        else if (strncmp(line, "TARGET=", 7) == 0 && g_ntargets < MAX_TARGETS) {
            /* Format: TARGET=id|name|host|port|critical(0/1)|optional_socket_unit */
            char *p = line + 7;
            target_t *t = &g_targets[g_ntargets];
            memset(t, 0, sizeof(*t));
            strcpy(t->status, "unknown");
            char *tok = strsep(&p, "|"); if (!tok) continue; snprintf(t->id, sizeof(t->id), "%.47s", tok);
            tok = strsep(&p, "|"); if (!tok) continue; snprintf(t->name, sizeof(t->name), "%.95s", tok);
            tok = strsep(&p, "|"); if (!tok) continue; snprintf(t->host, sizeof(t->host), "%.127s", tok);
            tok = strsep(&p, "|"); if (!tok) continue; t->port = atoi(tok);
            tok = strsep(&p, "|"); t->critical = (tok && atoi(tok) != 0);
            tok = strsep(&p, "|");
            if (tok && tok[0]) {
                t->socket_unit = true;
                snprintf(t->unit_name, sizeof(t->unit_name), "%.63s", tok);
            }
            g_ntargets++;
        }
    }
    fclose(f);
}

/* ==================== Feishu & WOL ==================== */

static void send_feishu_card(const char *title, const char *md, const char *color) {
    if (!g_webhook[0]) return;
    int pfd[2];
    if (pipe(pfd) < 0) return;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(pfd[0], STDIN_FILENO);
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) { dup2(dn, STDOUT_FILENO); dup2(dn, STDERR_FILENO); close(dn); }
        close(pfd[0]); close(pfd[1]);
        execlp("curl", "curl", "-sS", "--max-time", "8",
               "-H", "Content-Type: application/json",
               "--data-binary", "@-", g_webhook, (char *)NULL);
        _exit(127);
    }
    close(pfd[0]);
    FILE *wf = fdopen(pfd[1], "w");
    if (wf) {
        char ts[32], full_title[256], note[256];
        time_t now = time(NULL);
        struct tm tm; localtime_r(&now, &tm);
        strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm);
        if (g_keyword[0]) snprintf(full_title, sizeof(full_title), "【%s】%s", g_keyword, title);
        else snprintf(full_title, sizeof(full_title), "%s", title);
        snprintf(note, sizeof(note), "红魔 8 Pro (NX729J) 哨兵守护 • %s", ts);

        fputs("{\"msg_type\":\"interactive\",\"card\":{\"config\":{\"wide_screen_mode\":true},\"header\":{\"title\":{\"tag\":\"plain_text\",\"content\":", wf);
        json_escape(wf, full_title);
        fputs("},\"template\":", wf);
        json_escape(wf, color ? color : "blue");
        fputs("},\"elements\":[{\"tag\":\"div\",\"text\":{\"tag\":\"lark_md\",\"content\":", wf);
        json_escape(wf, md);
        fputs("}},{\"tag\":\"note\",\"elements\":[{\"tag\":\"plain_text\",\"content\":", wf);
        json_escape(wf, note);
        fputs("}]}]}}", wf);
        fclose(wf);
    } else {
        close(pfd[1]);
    }
    if (pid > 0) waitpid(pid, NULL, 0);
}

static bool tcp_probe(const char *host, int port, int timeout_ms, int *lat_ms) {
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    char pstr[16];
    snprintf(pstr, sizeof(pstr), "%d", port);
    if (getaddrinfo(host, pstr, &hints, &res) != 0 || !res) return false;

    bool ok = false;
    int fd = socket(res->ai_family, res->ai_socktype | SOCK_NONBLOCK, res->ai_protocol);
    if (fd >= 0) {
        int rc = connect(fd, res->ai_addr, res->ai_addrlen);
        if (rc == 0) {
            ok = true;
        } else if (errno == EINPROGRESS) {
            struct pollfd pfd = { .fd = fd, .events = POLLOUT };
            if (poll(&pfd, 1, timeout_ms) > 0) {
                int soerr = 0; socklen_t slen = sizeof(soerr);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &slen) == 0 && soerr == 0)
                    ok = true;
            }
        }
        close(fd);
    }
    freeaddrinfo(res);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    if (lat_ms) *lat_ms = (int)((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000);
    return ok;
}

static bool unit_active_probe(const char *unit) {
    pid_t p = fork();
    if (p == 0) {
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, 0); dup2(dn, 1); dup2(dn, 2); close(dn); }
        execlp("systemctl", "systemctl", "is-active", "--quiet", unit, (char *)NULL);
        _exit(1);
    }
    int st = 1;
    if (p > 0) waitpid(p, &st, 0);
    return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

static void send_wol_packet(void) {
    unsigned int b[6];
    if (sscanf(g_pc_mac, "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) return;
    uint8_t pkt[102];
    memset(pkt, 0xFF, 6);
    for (int i = 0; i < 16; i++)
        for (int j = 0; j < 6; j++)
            pkt[6 + i*6 + j] = (uint8_t)b[j];

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
    const char *bcasts[2] = { g_bcast_ip, "255.255.255.255" };
    int ports[2] = { 9, 7 };
    for (int i = 0; i < 2; i++) {
        for (int j = 0; j < 2; j++) {
            struct sockaddr_in sa;
            memset(&sa, 0, sizeof(sa));
            sa.sin_family = AF_INET;
            sa.sin_port = htons((uint16_t)ports[j]);
            inet_pton(AF_INET, bcasts[i], &sa.sin_addr);
            sendto(fd, pkt, sizeof(pkt), 0, (struct sockaddr *)&sa, sizeof(sa));
        }
    }
    close(fd);
}

static void *wol_thread(void *arg) {
    (void)arg;
    send_feishu_card("⚡ 收到远程开机指令", "**目标**：PC 台式机\n**动作**：已向局域网广播 WOL 魔术包，正在等待系统就绪...", "orange");
    send_wol_packet();
    bool ok = false;
    for (int i = 0; i < 30 && g_running; i++) {
        if (g_pc_ip[0] && tcp_probe(g_pc_ip, 22, 1500, NULL)) { ok = true; break; }
        sleep(2);
    }
    if (ok) send_feishu_card("🎉 台式机开机成功！", "**状态**：PC 主机已正常上线，SSH/网络服务已恢复。", "green");
    else send_feishu_card("⚠️ 唤醒等待超时", "已发送魔术包，但在 60 秒内未检测到 22 端口响应。请确认 PC 是否通电且开启了主板 WOL。", "grey");
    return NULL;
}

static void *monitor_thread(void *arg) {
    (void)arg;
    while (g_running) {
        char ts[16];
        time_t now = time(NULL);
        struct tm tm; localtime_r(&now, &tm);
        strftime(ts, sizeof(ts), "%H:%M:%S", &tm);

        for (int i = 0; i < g_ntargets && g_running; i++) {
            int ms = 0;
            bool ok = g_targets[i].socket_unit
                ? unit_active_probe(g_targets[i].unit_name)
                : tcp_probe(g_targets[i].host, g_targets[i].port, 3000, &ms);

            char alert_title[128] = "", alert_md[384] = "", alert_color[16] = "";
            pthread_mutex_lock(&g_mu);
            target_t *t = &g_targets[i];
            snprintf(t->last_check, sizeof(t->last_check), "%s", ts);
            t->latency_ms = ok ? ms : 0;
            bool was_down = (strcmp(t->status, "down") == 0);
            if (ok) {
                t->fail_count = 0;
                strcpy(t->status, "up");
                if (was_down) {
                    snprintf(alert_title, sizeof(alert_title), "服务恢复正常 ✅");
                    snprintf(alert_md, sizeof(alert_md), "**目标**：%s (`%s:%d`)\n**状态**：已恢复在线\n**当前延迟**：%dms", t->name, t->host, t->port, ms);
                    strcpy(alert_color, "green");
                }
            } else {
                t->fail_count++;
                if (t->fail_count == 3 && !was_down) {
                    strcpy(t->status, "down");
                    if (t->critical) {
                        snprintf(alert_title, sizeof(alert_title), "设备/服务掉线告警 🚨");
                        snprintf(alert_md, sizeof(alert_md), "**目标**：%s (`%s:%d`)\n**状态**：连续 3 次探测失败，已确认离线！", t->name, t->host, t->port);
                        strcpy(alert_color, "red");
                    }
                }
            }
            pthread_mutex_unlock(&g_mu);
            if (alert_title[0]) send_feishu_card(alert_title, alert_md, alert_color);
        }
        for (int s = 0; s < 45 && g_running; s++) sleep(1);
    }
    return NULL;
}

/* ==================== HTTP Response Helpers ==================== */

static void send_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n <= 0) break;
        p += n; len -= (size_t)n;
    }
}

static void send_simple(int fd, int code, const char *ctype, const char *body, size_t len) {
    char hdr[512];
    int n = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
        code, code == 200 ? "OK" : "Not Found", ctype, len);
    send_all(fd, hdr, (size_t)n);
    if (body && len > 0) send_all(fd, body, len);
}

static void send_file(int fd, const char *path, const char *ctype, const char *attach_name) {
    int f = open(path, O_RDONLY);
    if (f < 0) { send_simple(fd, 404, "text/plain", "Not Found", 9); return; }
    struct stat st;
    if (fstat(f, &st) < 0 || !S_ISREG(st.st_mode)) {
        close(f); send_simple(fd, 404, "text/plain", "Not Found", 9); return;
    }
    char hdr[512];
    int n;
    if (attach_name)
        n = snprintf(hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %lld\r\nContent-Disposition: attachment; filename=\"%s\"\r\nConnection: close\r\n\r\n",
            ctype, (long long)st.st_size, attach_name);
    else
        n = snprintf(hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %lld\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
            ctype, (long long)st.st_size);
    send_all(fd, hdr, (size_t)n);

    char *buf = malloc(262144);
    if (buf) {
        ssize_t r;
        while ((r = read(f, buf, 262144)) > 0) send_all(fd, buf, (size_t)r);
        free(buf);
    }
    close(f);
}

/* ==================== Port 8080: APK Serve ==================== */

typedef struct { char name[256]; off_t size; time_t mtime; } file_ent_t;
static int cmp_mtime_desc(const void *a, const void *b) {
    const file_ent_t *fa = a, *fb = b;
    return (fb->mtime > fa->mtime) - (fb->mtime < fa->mtime);
}

static bool ends_with(const char *s, const char *suf) {
    size_t sl = strlen(s), fl = strlen(suf);
    return sl >= fl && strcmp(s + sl - fl, suf) == 0;
}

static void handle_apk(int fd, const char *raw_path) {
    char path[512];
    url_decode(raw_path, path, sizeof(path));
    char *q = strchr(path, '?'); if (q) *q = '\0';

    if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
        file_ent_t ents[128];
        int cnt = 0;
        DIR *d = opendir(APK_ROOT);
        if (d) {
            struct dirent *de;
            while ((de = readdir(d)) && cnt < 128) {
                if (de->d_name[0] == '.') continue;
                if (!ends_with(de->d_name, ".apk") && !ends_with(de->d_name, ".txt")) continue;
                char full[512];
                snprintf(full, sizeof(full), "%s/%s", APK_ROOT, de->d_name);
                struct stat st;
                if (stat(full, &st) == 0 && S_ISREG(st.st_mode)) {
                    snprintf(ents[cnt].name, sizeof(ents[cnt].name), "%.255s", de->d_name);
                    ents[cnt].size = st.st_size;
                    ents[cnt].mtime = st.st_mtime;
                    cnt++;
                }
            }
            closedir(d);
        }
        qsort(ents, (size_t)cnt, sizeof(file_ent_t), cmp_mtime_desc);

        char *html = NULL; size_t hlen = 0;
        FILE *mf = open_memstream(&html, &hlen);
        fputs("<!doctype html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
              "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"><title>识渊 · 安装包</title>"
              "<style>:root{--paper:#ECEEF3;--card:#fff;--ink:#15171C;--muted:#6E7380;--accent:#C14A2F}"
              "*{box-sizing:border-box}body{margin:0;padding:24px 18px 60px;background:var(--paper);color:var(--ink);"
              "font:15px/1.6 system-ui,-apple-system,sans-serif}h1{font-size:22px;font-weight:600;margin:0 0 4px}"
              ".sub{color:var(--muted);font-size:13px;margin-bottom:20px}.card{background:var(--card);border-radius:16px;"
              "padding:16px 18px;margin-bottom:12px;box-shadow:0 2px 8px rgba(0,0,0,.05)}.name{font-weight:600;font-size:15px;word-break:break-all}"
              ".meta{color:var(--muted);font-size:12.5px;margin-top:4px}a.btn{display:inline-block;margin-top:12px;padding:10px 18px;"
              "background:var(--accent);color:#fff;text-decoration:none;border-radius:11px;font-weight:600;font-size:14px}"
              ".empty{color:var(--muted);text-align:center;padding:40px 0}.tip{color:var(--muted);font-size:12.5px;margin-top:24px;line-height:1.7}</style></head>"
              "<body><h1>识渊 · 安装包</h1><div class=\"sub\">只在 Tailscale 内网可达</div>", mf);
        if (cnt == 0) {
            fputs("<div class=\"empty\">还没有安装包。<br>把 .apk 放进手机的 ~/apk/ 就会出现在这里。</div>", mf);
        } else {
            for (int i = 0; i < cnt; i++) {
                char sz[32], mt[32], enc[512];
                human_size(ents[i].size, sz, sizeof(sz));
                struct tm tm; localtime_r(&ents[i].mtime, &tm);
                strftime(mt, sizeof(mt), "%m-%d %H:%M", &tm);
                url_encode(ents[i].name, enc, sizeof(enc));
                fprintf(mf, "<div class=\"card\"><div class=\"name\">%s</div><div class=\"meta\">%s · %s</div>"
                            "<a class=\"btn\" href=\"/dl/%s\">下载</a></div>", ents[i].name, sz, mt, enc);
            }
        }
        fputs("<div class=\"tip\">装的时候如果弹出「外部来源应用」的风险页，<br>要勾选「已了解应用的风险检测结果」再点「继续安装」。</div></body></html>", mf);
        fclose(mf);
        send_simple(fd, 200, "text/html; charset=utf-8", html, hlen);
        free(html);
        return;
    }

    if (strncmp(path, "/magpie/", 8) == 0) {
        const char *name = path + 8;
        if (strchr(name, '/') || (strcmp(name, "client.ps1") && strcmp(name, "client.sh") && strcmp(name, "README.txt"))) {
            send_simple(fd, 404, "text/plain", "Not Found", 9); return;
        }
        char full[512];
        snprintf(full, sizeof(full), "%s/%.480s", MAGPIE_ROOT, name);
        send_file(fd, full, "text/plain; charset=utf-8", NULL);
        return;
    }

    if (strncmp(path, "/dl/", 4) == 0) {
        const char *name = path + 4;
        if (strchr(name, '/') || name[0] == '.' || (!ends_with(name, ".apk") && !ends_with(name, ".txt"))) {
            send_simple(fd, 404, "text/plain", "Not Found", 9); return;
        }
        char full[512];
        snprintf(full, sizeof(full), "%s/%.480s", APK_ROOT, name);
        send_file(fd, full, ends_with(name, ".apk") ? "application/vnd.android.package-archive" : "text/plain; charset=utf-8", name);
        return;
    }

    send_simple(fd, 404, "text/plain", "Not Found", 9);
}

/* ==================== Port 8088: Sentinel ==================== */

static const char SENTINEL_HTML[] =
"<!DOCTYPE html><html><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
"<title>NX729J 全天候哨兵 &amp; 控制中心</title><style>"
"body{background:#0f172a;color:#f8fafc;font-family:-apple-system,system-ui,sans-serif;margin:0;padding:20px}"
".header{display:flex;justify-content:space-between;align-items:center;border-bottom:1px solid #334155;padding-bottom:15px;margin-bottom:20px;flex-wrap:wrap;gap:10px}"
"h1{margin:0;font-size:20px;font-weight:600;color:#38bdf8}.actions{display:flex;gap:10px;flex-wrap:wrap}"
"button.btn-wake{background:linear-gradient(135deg,#f59e0b,#d97706);border:none;color:#fff;padding:8px 16px;border-radius:8px;font-weight:600;font-size:13px;cursor:pointer}"
".grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(280px,1fr));gap:16px}"
".card{background:#1e293b;border-radius:12px;padding:16px;border:1px solid #334155}.card.up{border-left:4px solid #10b981}.card.down{border-left:4px solid #ef4444}"
".name{font-weight:600;font-size:15px;margin-bottom:6px}.addr{color:#94a3b8;font-size:12px;font-family:monospace}"
".stat{margin-top:12px;display:flex;justify-content:space-between;font-size:13px;align-items:center}"
".badge{padding:2px 8px;border-radius:9999px;font-size:11px;font-weight:600}.badge.up{background:#064e3b;color:#6ee7b7}.badge.down{background:#7f1d1d;color:#fca5a5}"
".footer{margin-top:30px;text-align:center;color:#64748b;font-size:12px}</style></head><body>"
"<div class=\"header\"><h1>🛡️ 红魔 8 Pro (NX729J) 哨兵 &amp; 控制中心</h1><div class=\"actions\">"
"<a href=\"/aria\" target=\"_blank\" style=\"text-decoration:none\"><button class=\"btn-wake\" style=\"background:linear-gradient(135deg,#10b981,#059669)\">📥 离线下载控制台</button></a>"
"<button class=\"btn-wake\" onclick=\"wakePC()\">⚡ 唤醒台式机 (WOL)</button></div></div>"
"<div style=\"font-size:12px;color:#94a3b8;margin-bottom:15px\">全天候自愈巡检 (Pure C) • <span id=\"time\"></span></div>"
"<div class=\"grid\" id=\"grid\"></div><div class=\"footer\">Powered by RedMagic 8 Pro (NX729J) Mainline Linux 6.18</div><script>"
"async function refresh(){try{const r=await fetch('/api/status');const d=await r.json();const g=document.getElementById('grid');g.innerHTML='';"
"document.getElementById('time').innerText=new Date().toLocaleTimeString();for(const k in d){const x=d[k],u=x.status==='up';"
"g.innerHTML+=`<div class=\"card ${u?'up':'down'}\"><div class=\"name\">${x.name}</div><div class=\"addr\">${x.host}:${x.port}</div>"
"<div class=\"stat\"><span class=\"badge ${u?'up':'down'}\">${u?'在线':'离线'}</span><span style=\"color:${u?'#38bdf8':'#ef4444'}\">${u?x.latency_ms+' ms':'无响应'}</span></div></div>`}}catch(e){}}"
"async function wakePC(){if(confirm('确定要向台式机广播 WOL 开机魔术包吗？')){const r=await fetch('/api/wake',{method:'POST'});const j=await r.json();alert(j.msg||'已发送');}}"
"refresh();setInterval(refresh,5000);</script></body></html>";

static void handle_sentinel(int fd, const char *method, const char *path) {
    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/wake") == 0) {
        pthread_t wt;
        if (pthread_create(&wt, NULL, wol_thread, NULL) == 0) pthread_detach(wt);
        const char *resp = "{\"ok\":true,\"msg\":\"WOL 唤醒包已广播，已推送飞书进度\"}";
        send_simple(fd, 200, "application/json", resp, strlen(resp));
        return;
    }
    if (strncmp(path, "/aria", 5) == 0) {
        send_file(fd, ARIA_HTML, "text/html; charset=utf-8", NULL);
        return;
    }
    if (strcmp(path, "/api/status") == 0) {
        char *buf = NULL; size_t len = 0;
        FILE *mf = open_memstream(&buf, &len);
        fputc('{', mf);
        pthread_mutex_lock(&g_mu);
        for (int i = 0; i < g_ntargets; i++) {
            const target_t *t = &g_targets[i];
            if (i) fputc(',', mf);
            json_escape(mf, t->id);
            fputs(":{\"name\":", mf); json_escape(mf, t->name);
            fputs(",\"host\":", mf); json_escape(mf, t->host);
            fprintf(mf, ",\"port\":%d,\"status\":", t->port); json_escape(mf, t->status);
            fprintf(mf, ",\"fail_count\":%d,\"latency_ms\":%d,\"last_check\":", t->fail_count, t->latency_ms);
            json_escape(mf, t->last_check);
            fputc('}', mf);
        }
        pthread_mutex_unlock(&g_mu);
        fputc('}', mf);
        fclose(mf);
        send_simple(fd, 200, "application/json", buf, len);
        free(buf);
        return;
    }
    send_simple(fd, 200, "text/html; charset=utf-8", SENTINEL_HTML, sizeof(SENTINEL_HTML) - 1);
}

/* ==================== Socket Listener & Dispatch ==================== */

typedef struct { int cfd; int which; } conn_arg_t;

static void *conn_worker(void *arg) {
    conn_arg_t *ca = arg;
    int fd = ca->cfd, which = ca->which;
    free(ca);

    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    char req[2048];
    ssize_t n = recv(fd, req, sizeof(req) - 1, 0);
    if (n > 0) {
        req[n] = '\0';
        char method[16] = "", path[512] = "";
        if (sscanf(req, "%15s %511s", method, path) == 2) {
            if (which == 0) handle_apk(fd, path);
            else handle_sentinel(fd, method, path);
        }
    }
    close(fd);
    return NULL;
}

static int make_listener(int port) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = INADDR_ANY;
    sa.sin_port = htons((uint16_t)port);
    if (bind(s, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(s, 32) < 0) {
        close(s); return -1;
    }
    return s;
}

int main(void) {
    signal(SIGTERM, handle_sig);
    signal(SIGINT, handle_sig);
    signal(SIGPIPE, SIG_IGN);

    load_config();
    mkdir(APK_ROOT, 0755);

    int l_apk  = make_listener(g_apk_port);
    int l_sent = make_listener(g_sent_port);
    if (l_apk < 0 || l_sent < 0) {
        fprintf(stderr, "nx-miniweb: bind failed (apk=%d, sentinel=%d): %s\n", l_apk, l_sent, strerror(errno));
        return 1;
    }

    pthread_t mt;
    pthread_create(&mt, NULL, monitor_thread, NULL);
    fprintf(stderr, "nx-miniweb (C) listening on :%d (apk) and :%d (sentinel, %d targets)\n",
            g_apk_port, g_sent_port, g_ntargets);

    struct pollfd pfds[2] = {
        { .fd = l_apk,  .events = POLLIN },
        { .fd = l_sent, .events = POLLIN },
    };
    while (g_running) {
        int pr = poll(pfds, 2, 1000);
        if (pr <= 0) continue;
        for (int i = 0; i < 2; i++) {
            if (pfds[i].revents & POLLIN) {
                int cfd = accept(pfds[i].fd, NULL, NULL);
                if (cfd >= 0) {
                    conn_arg_t *ca = malloc(sizeof(conn_arg_t));
                    if (ca) {
                        ca->cfd = cfd; ca->which = i;
                        pthread_t ct;
                        if (pthread_create(&ct, NULL, conn_worker, ca) == 0) pthread_detach(ct);
                        else { free(ca); close(cfd); }
                    } else close(cfd);
                }
            }
        }
    }

    close(l_apk); close(l_sent);
    return 0;
}
