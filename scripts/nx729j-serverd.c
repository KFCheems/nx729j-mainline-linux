/*
 * nx729j-serverd.c - Ultra-lightweight (<1MB RSS) 24/7 Hardware Controller
 * for Nubia RedMagic 8 Pro (NX729J)
 * - Smart Hardware Bypass Charging (75-80-85% configurable SoC band via qcom-battmgr)
 * - Smart Turbo Cooling Fan curve (25 kHz PWM + tachometer + hysteresis)
 * - Power-Outage Low-Battery Safe Shutdown (graceful poweroff if USB lost & SoC <= 12%)
 * - Optional Auto Fan RGB Status Indicator via nx-rgb
 * - Publishes live JSON telemetry to /run/nx729j-serverd.json
 *
 * Build: gcc -O2 -Wall -Wextra -o nx729j-serverd nx729j-serverd.c -lm
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define BAT_DIR     "/sys/class/power_supply/qcom-battmgr-bat"
#define USB_DIR     "/sys/class/power_supply/qcom-battmgr-usb"
#define NET_STATE   "/run/nx729j-net.json"
#define CONFIG_FILE "/etc/nx729j-serverd.conf"
#define STATE_FILE  "/run/nx729j-serverd.json"
#define STATE_TMP   "/run/nx729j-serverd.json.tmp"

static volatile sig_atomic_t g_running = 1;

static void handle_sig(int sig) {
    (void)sig;
    g_running = 0;
}

static void log_msg(const char *level, const char *msg) {
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    fprintf(stdout, "%04d-%02d-%02d %02d:%02d:%02d [nx729j-serverd] %s: %s\n",
            tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
            tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec, level, msg);
    fflush(stdout);
}

static bool read_str(const char *path, char *buf, size_t sz) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        buf[0] = '\0';
        return false;
    }
    ssize_t n = read(fd, buf, sz - 1);
    close(fd);
    if (n < 0) {
        buf[0] = '\0';
        return false;
    }
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ' || buf[n - 1] == '\t'))
        buf[--n] = '\0';
    return true;
}

static bool read_int(const char *path, int *out) {
    char buf[64];
    if (!read_str(path, buf, sizeof(buf)) || buf[0] == '\0') return false;
    char *end = NULL;
    long v = strtol(buf, &end, 10);
    if (end == buf) return false;
    *out = (int)v;
    return true;
}

static bool write_str(const char *path, const char *val) {
    int fd = open(path, O_WRONLY);
    if (fd < 0) return false;
    char buf[128];
    int len = snprintf(buf, sizeof(buf), "%s\n", val);
    ssize_t w = write(fd, buf, (size_t)len);
    close(fd);
    return w == len;
}

static void run_cmd_quiet(const char *cmd, const char *arg1) {
    pid_t pid = fork();
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        execl(cmd, cmd, arg1, (char *)NULL);
        _exit(127);
    } else if (pid > 0) {
        int st = 0;
        waitpid(pid, &st, 0);
    }
}

/* Lightweight JSON key readers for /etc/nx729j-serverd.conf */
static bool json_get_bool(const char *buf, const char *key, bool def) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(buf, pat);
    if (!p) return def;
    p = strchr(p + strlen(pat), ':');
    if (!p) return def;
    p++;
    while (*p && isspace((unsigned char)*p)) p++;
    if (strncmp(p, "true", 4) == 0) return true;
    if (strncmp(p, "false", 5) == 0) return false;
    return def;
}

static double json_get_num(const char *buf, const char *key, double def) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(buf, pat);
    if (!p) return def;
    p = strchr(p + strlen(pat), ':');
    if (!p) return def;
    p++;
    while (*p && isspace((unsigned char)*p)) p++;
    char *end = NULL;
    double v = strtod(p, &end);
    return (end != p) ? v : def;
}

static void json_get_str(const char *buf, const char *key, const char *def, char *out, size_t sz) {
    snprintf(out, sz, "%s", def);
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(buf, pat);
    if (!p) return;
    p = strchr(p + strlen(pat), ':');
    if (!p) return;
    p = strchr(p, '"');
    if (!p) return;
    p++;
    const char *e = strchr(p, '"');
    if (!e) return;
    size_t len = (size_t)(e - p);
    if (len >= sz) len = sz - 1;
    memcpy(out, p, len);
    out[len] = '\0';
}

typedef struct {
    bool bypass_enabled;
    int soc_min;
    int soc_target;
    int soc_max;
    char fan_mode[16];
    int fan_manual_pwm;
    double fan_temp_off;
    double fan_temp_min;
    int fan_pwm_min;
    double fan_temp_max;
    int fan_pwm_max;
    double batt_temp_fan_on;
    int low_batt_shutdown_soc;
    bool rgb_status_enabled;
    double poll_interval;
} serverd_cfg_t;

static void load_config(serverd_cfg_t *c) {
    c->bypass_enabled = true;
    c->soc_min = 75;
    c->soc_target = 80;
    c->soc_max = 85;
    snprintf(c->fan_mode, sizeof(c->fan_mode), "auto");
    c->fan_manual_pwm = 0;
    c->fan_temp_off = 45.0;
    c->fan_temp_min = 50.0;
    c->fan_pwm_min = 64;
    c->fan_temp_max = 75.0;
    c->fan_pwm_max = 255;
    c->batt_temp_fan_on = 38.0;
    c->low_batt_shutdown_soc = 12;
    c->rgb_status_enabled = false;
    c->poll_interval = 5.0;

    char buf[4096];
    if (!read_str(CONFIG_FILE, buf, sizeof(buf))) return;

    c->bypass_enabled = json_get_bool(buf, "bypass_enabled", c->bypass_enabled);
    c->soc_min = (int)json_get_num(buf, "soc_min", c->soc_min);
    c->soc_target = (int)json_get_num(buf, "soc_target", c->soc_target);
    c->soc_max = (int)json_get_num(buf, "soc_max", c->soc_max);
    json_get_str(buf, "fan_mode", "auto", c->fan_mode, sizeof(c->fan_mode));
    c->fan_manual_pwm = (int)json_get_num(buf, "fan_manual_pwm", c->fan_manual_pwm);
    c->fan_temp_off = json_get_num(buf, "fan_temp_off", c->fan_temp_off);
    c->fan_temp_min = json_get_num(buf, "fan_temp_min", c->fan_temp_min);
    c->fan_pwm_min = (int)json_get_num(buf, "fan_pwm_min", c->fan_pwm_min);
    c->fan_temp_max = json_get_num(buf, "fan_temp_max", c->fan_temp_max);
    c->fan_pwm_max = (int)json_get_num(buf, "fan_pwm_max", c->fan_pwm_max);
    c->batt_temp_fan_on = json_get_num(buf, "batt_temp_fan_on", c->batt_temp_fan_on);
    c->low_batt_shutdown_soc = (int)json_get_num(buf, "low_batt_shutdown_soc", c->low_batt_shutdown_soc);
    c->rgb_status_enabled = json_get_bool(buf, "rgb_status_enabled", c->rgb_status_enabled);
    c->poll_interval = json_get_num(buf, "poll_interval", c->poll_interval);
    if (c->poll_interval < 1.0) c->poll_interval = 1.0;
}

static bool find_fan_hwmon(char *out, size_t sz) {
    DIR *d = opendir("/sys/class/hwmon");
    if (!d) return false;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, "hwmon", 5) != 0) continue;
        char p[300], name[64];
        snprintf(p, sizeof(p), "/sys/class/hwmon/%.32s/name", de->d_name);
        if (read_str(p, name, sizeof(name)) && strcmp(name, "pwmfan") == 0) {
            snprintf(out, sz, "/sys/class/hwmon/%.32s", de->d_name);
            closedir(d);
            return true;
        }
    }
    closedir(d);
    return false;
}

static bool str_has_ci(const char *s, const char *sub) {
    size_t n = strlen(sub);
    for (const char *p = s; *p; p++) {
        size_t i = 0;
        while (i < n && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)sub[i])) i++;
        if (i == n) return true;
    }
    return false;
}

static double read_cpu_max_temp_c(void) {
    DIR *d = opendir("/sys/class/thermal");
    if (!d) return 0.0;
    double max_t = 0.0;
    double fallback_t = 0.0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, "thermal_zone", 12) != 0) continue;
        char tp[300], vp[300], ttype[64];
        snprintf(tp, sizeof(tp), "/sys/class/thermal/%.32s/type", de->d_name);
        snprintf(vp, sizeof(vp), "/sys/class/thermal/%.32s/temp", de->d_name);
        int v = 0;
        if (!read_int(vp, &v)) continue;
        if (v > 10000 && v < 120000 && (v / 1000.0) > fallback_t)
            fallback_t = v / 1000.0;
        if (read_str(tp, ttype, sizeof(ttype)) &&
            (str_has_ci(ttype, "cpu") || str_has_ci(ttype, "soc") ||
             str_has_ci(ttype, "gpuss") || str_has_ci(ttype, "nspss") || str_has_ci(ttype, "skin"))) {
            if (v > 0 && v < 130000 && (v / 1000.0) > max_t)
                max_t = v / 1000.0;
        }
    }
    closedir(d);
    if (max_t == 0.0) max_t = fallback_t;
    return round(max_t * 10.0) / 10.0;
}

static double read_load1(void) {
    char buf[64];
    if (!read_str("/proc/loadavg", buf, sizeof(buf))) return 0.0;
    return strtod(buf, NULL);
}

static void get_current_behaviour(char *out, size_t sz) {
    char buf[128];
    snprintf(out, sz, "unknown");
    if (!read_str(BAT_DIR "/charge_behaviour", buf, sizeof(buf))) return;
    char *l = strchr(buf, '[');
    if (!l) return;
    char *r = strchr(l + 1, ']');
    if (!r) return;
    size_t len = (size_t)(r - (l + 1));
    if (len >= sz) len = sz - 1;
    memcpy(out, l + 1, len);
    out[len] = '\0';
}

int main(void) {
    signal(SIGTERM, handle_sig);
    signal(SIGINT, handle_sig);

    char fan_hw[128] = "";
    bool has_fan = find_fan_hwmon(fan_hw, sizeof(fan_hw));
    bool has_bat = (access(BAT_DIR, F_OK) == 0);
    bool rgb_avail = (access("/usr/local/bin/nx-rgb", X_OK) == 0);

    char msg[256];
    snprintf(msg, sizeof(msg), "Starting nx729j-serverd (C) (fan_hw=%s, bat=%d)",
             has_fan ? fan_hw : "none", has_bat);
    log_msg("INFO", msg);

    char desired_mode[32] = "";
    int last_pwm = -1;
    bool fan_active = false;
    int low_batt_strikes = 0;
    int last_usb_online = -1;
    char last_rgb[16] = "off";

    while (g_running) {
        serverd_cfg_t cfg;
        load_config(&cfg);
        if (!has_fan) has_fan = find_fan_hwmon(fan_hw, sizeof(fan_hw));

        int cap = -1, vbat = 0, ibat = 0, btemp_raw = 0, usb_online = 0, vusb = 0, iusb = 0;
        bool has_cap = read_int(BAT_DIR "/capacity", &cap);
        bool has_vbat = read_int(BAT_DIR "/voltage_now", &vbat);
        bool has_ibat = read_int(BAT_DIR "/current_now", &ibat);
        bool has_btemp = read_int(BAT_DIR "/temp", &btemp_raw);
        double btemp_c = has_btemp ? round((btemp_raw / 10.0) * 10.0) / 10.0 : 0.0;
        read_int(USB_DIR "/online", &usb_online);
        bool has_vusb = read_int(USB_DIR "/voltage_now", &vusb);
        bool has_iusb = read_int(USB_DIR "/current_now", &iusb);
        double cpu_temp_c = read_cpu_max_temp_c();
        double load1 = read_load1();

        /* 1. Power-outage & low-battery safe shutdown */
        if (last_usb_online != -1 && (usb_online != 0) != (last_usb_online != 0)) {
            snprintf(msg, sizeof(msg), "USB power %s (SoC=%d%%, Vbat=%d)",
                     usb_online ? "RESTORED" : "LOST", cap, vbat);
            log_msg("WARNING", msg);
        }
        last_usb_online = usb_online ? 1 : 0;

        if (!usb_online && has_cap && cap <= cfg.low_batt_shutdown_soc) {
            low_batt_strikes++;
            snprintf(msg, sizeof(msg), "USB OFFLINE & LOW BATTERY (%d%% <= %d%%), strike %d/3",
                     cap, cfg.low_batt_shutdown_soc, low_batt_strikes);
            log_msg("CRITICAL", msg);
            if (low_batt_strikes >= 3) {
                sync();
                run_cmd_quiet("/bin/systemctl", "poweroff");
                break;
            }
        } else {
            low_batt_strikes = 0;
        }

        /* 2. Smart Hardware Bypass Charging */
        char cur_beh[32];
        get_current_behaviour(cur_beh, sizeof(cur_beh));
        if (cfg.bypass_enabled && has_bat && has_cap) {
            if (desired_mode[0] == '\0') {
                if (cap < cfg.soc_min) snprintf(desired_mode, sizeof(desired_mode), "auto");
                else if (cap > cfg.soc_max) snprintf(desired_mode, sizeof(desired_mode), "force-discharge");
                else snprintf(desired_mode, sizeof(desired_mode), "inhibit-charge");
            } else {
                if (strcmp(desired_mode, "auto") == 0 && cap >= cfg.soc_target)
                    snprintf(desired_mode, sizeof(desired_mode), "inhibit-charge");
                else if (strcmp(desired_mode, "force-discharge") == 0 && cap <= cfg.soc_target)
                    snprintf(desired_mode, sizeof(desired_mode), "inhibit-charge");
                else if (strcmp(desired_mode, "inhibit-charge") == 0) {
                    if (cap < cfg.soc_min) snprintf(desired_mode, sizeof(desired_mode), "auto");
                    else if (cap > cfg.soc_max) snprintf(desired_mode, sizeof(desired_mode), "force-discharge");
                }
            }
            if (strcmp(cur_beh, desired_mode) != 0) {
                if (write_str(BAT_DIR "/charge_behaviour", desired_mode)) {
                    snprintf(msg, sizeof(msg), "Charge behaviour: %s -> %s (SoC=%d%%)", cur_beh, desired_mode, cap);
                    log_msg("INFO", msg);
                    snprintf(cur_beh, sizeof(cur_beh), "%s", desired_mode);
                }
            }
        }

        /* 3. Smart Turbo Cooling Fan curve */
        int rpm = 0;
        if (has_fan) {
            int target_pwm = 0;
            if (strcmp(cfg.fan_mode, "manual") == 0) {
                target_pwm = cfg.fan_manual_pwm;
                if (target_pwm < 0) target_pwm = 0;
                if (target_pwm > 255) target_pwm = 255;
                fan_active = (target_pwm > 0);
            } else {
                bool batt_hot = (btemp_c >= cfg.batt_temp_fan_on);
                if (!fan_active && (cpu_temp_c >= cfg.fan_temp_min || batt_hot))
                    fan_active = true;
                else if (fan_active && cpu_temp_c <= cfg.fan_temp_off && btemp_c < (cfg.batt_temp_fan_on - 3.0))
                    fan_active = false;

                if (!fan_active) {
                    target_pwm = 0;
                } else {
                    double denom = cfg.fan_temp_max - cfg.fan_temp_min;
                    if (denom < 1.0) denom = 1.0;
                    double ratio = (cpu_temp_c - cfg.fan_temp_min) / denom;
                    if (ratio < 0.0) ratio = 0.0;
                    if (ratio > 1.0) ratio = 1.0;
                    target_pwm = (int)llround(cfg.fan_pwm_min + ratio * (cfg.fan_pwm_max - cfg.fan_pwm_min));
                    if (batt_hot && target_pwm < 120) target_pwm = 120;
                }
            }
            if (target_pwm != last_pwm) {
                char pwm_path[160], pwm_val[16];
                snprintf(pwm_path, sizeof(pwm_path), "%s/pwm1", fan_hw);
                snprintf(pwm_val, sizeof(pwm_val), "%d", target_pwm);
                if (write_str(pwm_path, pwm_val)) {
                    snprintf(msg, sizeof(msg), "Fan PWM: %d -> %d (CPU=%.1fC, Batt=%.1fC)",
                             last_pwm, target_pwm, cpu_temp_c, btemp_c);
                    log_msg("INFO", msg);
                    last_pwm = target_pwm;
                }
            }
            char rpm_path[160];
            snprintf(rpm_path, sizeof(rpm_path), "%s/fan1_input", fan_hw);
            read_int(rpm_path, &rpm);
        }

        /* 4. Optional Auto RGB Status */
        if (rgb_avail && cfg.rgb_status_enabled) {
            char net_buf[512];
            bool is_cell = (read_str(NET_STATE, net_buf, sizeof(net_buf)) && strstr(net_buf, "\"cellular\""));
            const char *want = (cpu_temp_c >= 70.0 || !usb_online) ? "red" :
                               is_cell ? "amber" : (load1 >= 3.0) ? "blue" : "green";
            if (strcmp(want, last_rgb) != 0) {
                run_cmd_quiet("/usr/local/bin/nx-rgb", want);
                snprintf(last_rgb, sizeof(last_rgb), "%s", want);
            }
        }

        /* 5. Publish /run/nx729j-serverd.json atomically */
        char bat_status[32];
        read_str(BAT_DIR "/status", bat_status, sizeof(bat_status));
        FILE *fp = fopen(STATE_TMP, "w");
        if (fp) {
            fprintf(fp,
                "{\n"
                "  \"timestamp\": %lld,\n"
                "  \"cpu_max_temp_c\": %.1f,\n"
                "  \"load1\": %.2f,\n"
                "  \"battery\": {\n"
                "    \"capacity_pct\": %d,\n"
                "    \"status\": \"%s\",\n"
                "    \"charge_behaviour\": \"%s\",\n"
                "    \"voltage_mv\": %.1f,\n"
                "    \"current_ma\": %.1f,\n"
                "    \"temp_c\": %.1f,\n"
                "    \"low_batt_shutdown_soc\": %d\n"
                "  },\n"
                "  \"usb\": {\n"
                "    \"online\": %s,\n"
                "    \"voltage_mv\": %.1f,\n"
                "    \"current_ma\": %.1f\n"
                "  },\n"
                "  \"fan\": {\n"
                "    \"mode\": \"%s\",\n"
                "    \"pwm\": %d,\n"
                "    \"rpm\": %d\n"
                "  },\n"
                "  \"rgb\": {\n"
                "    \"available\": %s,\n"
                "    \"color\": \"%s\"\n"
                "  }\n"
                "}\n",
                (long long)time(NULL), cpu_temp_c, load1,
                has_cap ? cap : 0, bat_status, cur_beh,
                has_vbat ? vbat / 1000.0 : 0.0,
                has_ibat ? ibat / 1000.0 : 0.0,
                btemp_c, cfg.low_batt_shutdown_soc,
                usb_online ? "true" : "false",
                has_vusb ? vusb / 1000.0 : 0.0,
                has_iusb ? iusb / 1000.0 : 0.0,
                cfg.fan_mode, last_pwm >= 0 ? last_pwm : 0, rpm,
                rgb_avail ? "true" : "false", last_rgb);
            fclose(fp);
            rename(STATE_TMP, STATE_FILE);
        }

        /* Interruptible sleep */
        int sleep_ms = (int)(cfg.poll_interval * 1000.0);
        for (int elapsed = 0; elapsed < sleep_ms && g_running; elapsed += 250)
            usleep(250000);
    }

    log_msg("INFO", "nx729j-serverd (C) stopped cleanly");
    return 0;
}
