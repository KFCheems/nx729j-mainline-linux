/*
 * nx-gamesw.c - Ultra-lightweight (<1.5MB RSS) Physical Red Game Switch Daemon
 * Reads SM8550 TLMM (f100000.pinctrl) GPIO 17 & GPIO 85 directly via Linux GPIO v2 ioctl:
 *   - UP   (17=0, 85=1) -> Interactive Desktop / Performance Mode:
 *       Online all 8 cores (incl. Cortex-X3 CPU7), unlock X3 max freq, fast schedutil,
 *       OLED on, labwc desktop, RT SCHED_FIFO priority + big-core pinning for nx-vmouse/labwc
 *   - DOWN (17=1, 85=0) -> Silent Server Mode:
 *       Stop desktop (unless DP-1 docked), OLED off, offline CPU6 & Cortex-X3 CPU7
 *       (leaving 3x A510 + 3x mid cores = 6 cores, eliminating prime-core leakage),
 *       calm schedutil, fan/RGB auto
 *
 * Build: gcc -O2 -Wall -Wextra -o nx-gamesw nx-gamesw.c
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/gpio.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define RUN_FILE "/run/nx729j-gamesw.json"
#define RUN_TMP  "/run/nx729j-gamesw.json.tmp"

static volatile sig_atomic_t g_running = 1;

static void handle_sig(int sig) {
    (void)sig;
    g_running = 0;
}

static void log_msg(const char *msg) {
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    fprintf(stdout, "[%04d-%02d-%02d %02d:%02d:%02d] %s\n",
            tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
            tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec, msg);
    fflush(stdout);
}

static void write_sysfs(const char *path, const char *val) {
    int fd = open(path, O_WRONLY);
    if (fd < 0) return;
    ssize_t r = write(fd, val, strlen(val));
    (void)r;
    close(fd);
}

static void read_sysfs(const char *path, char *buf, size_t sz) {
    buf[0] = '\0';
    int fd = open(path, O_RDONLY);
    if (fd < 0) return;
    ssize_t n = read(fd, buf, sz - 1);
    close(fd);
    if (n > 0) {
        buf[n] = '\0';
        while (n > 0 && (buf[n-1] == '\n' || buf[n-1] == '\r' || buf[n-1] == ' ')) buf[--n] = '\0';
    }
}

static bool find_tlmm_chip(char *out, size_t sz) {
    DIR *d = opendir("/dev");
    if (!d) return false;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, "gpiochip", 8) != 0) continue;
        char path[64];
        snprintf(path, sizeof(path), "/dev/%.32s", de->d_name);
        int fd = open(path, O_RDONLY);
        if (fd < 0) continue;
        struct gpiochip_info info;
        memset(&info, 0, sizeof(info));
        bool match = (ioctl(fd, GPIO_GET_CHIPINFO_IOCTL, &info) == 0 &&
                      strstr(info.label, "f100000.pinctrl") != NULL);
        close(fd);
        if (match) {
            snprintf(out, sz, "%s", path);
            closedir(d);
            return true;
        }
    }
    closedir(d);
    snprintf(out, sz, "/dev/gpiochip9");
    return false;
}

static bool is_dp_connected(void) {
    char buf[32];
    read_sysfs("/sys/class/drm/card1-DP-1/status", buf, sizeof(buf));
    return strncmp(buf, "connected", 9) == 0;
}

static void run_cmd(const char *a0, const char *a1, const char *a2, bool bg) {
    pid_t pid = fork();
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        execl(a0, a0, a1, a2, (char *)NULL);
        _exit(127);
    } else if (pid > 0 && !bg) {
        int st = 0;
        waitpid(pid, &st, 0);
    }
}

static void tune_desktop_rt_bg(void) {
    pid_t pid = fork();
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        execl("/bin/sh", "sh", "-c",
              "sleep 1.5; "
              "VP=$(pgrep -x nx-vmouse | head -n1); "
              "if [ -n \"$VP\" ]; then taskset -cp 3-6 \"$VP\"; chrt -f -p 20 \"$VP\"; fi; "
              "LP=$(pgrep -x labwc | head -n1); "
              "if [ -n \"$LP\" ]; then taskset -cp 3-7 \"$LP\"; renice -n -10 -p \"$LP\"; fi",
              (char *)NULL);
        _exit(0);
    }
}

static void apply_cpu_profile(bool turbo) {
    if (turbo) {
        write_sysfs("/sys/devices/system/cpu/cpu6/online", "1");
        write_sysfs("/sys/devices/system/cpu/cpu7/online", "1");
        char hwmax[32];
        read_sysfs("/sys/devices/system/cpu/cpufreq/policy7/cpuinfo_max_freq", hwmax, sizeof(hwmax));
        if (hwmax[0])
            write_sysfs("/sys/devices/system/cpu/cpufreq/policy7/scaling_max_freq", hwmax);
        write_sysfs("/sys/devices/system/cpu/cpufreq/policy0/schedutil/rate_limit_us", "500");
        write_sysfs("/sys/devices/system/cpu/cpufreq/policy3/schedutil/rate_limit_us", "500");
        write_sysfs("/sys/devices/system/cpu/cpufreq/policy7/schedutil/rate_limit_us", "500");
    } else {
        write_sysfs("/sys/devices/system/cpu/cpufreq/policy0/schedutil/rate_limit_us", "4000");
        write_sysfs("/sys/devices/system/cpu/cpufreq/policy3/schedutil/rate_limit_us", "4000");
        write_sysfs("/sys/devices/system/cpu/cpu7/online", "0");
        write_sysfs("/sys/devices/system/cpu/cpu6/online", "0");
    }
}

static void write_state(const char *mode, bool g17, bool g85) {
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    char online[32];
    read_sysfs("/sys/devices/system/cpu/online", online, sizeof(online));
    FILE *fp = fopen(RUN_TMP, "w");
    if (!fp) return;
    fprintf(fp,
        "{\n"
        "  \"mode\": \"%s\",\n"
        "  \"profile\": \"%s\",\n"
        "  \"cpus_online\": \"%s\",\n"
        "  \"gpio17\": %s,\n"
        "  \"gpio85\": %s,\n"
        "  \"updated_at\": \"%04d-%02d-%02d %02d:%02d:%02d\"\n"
        "}\n",
        mode,
        strcmp(mode, "turbo") == 0 ? "interactive-desktop" : "silent-server",
        online[0] ? online : "0-7",
        g17 ? "true" : "false",
        g85 ? "true" : "false",
        tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
        tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);
    fclose(fp);
    rename(RUN_TMP, RUN_FILE);
}

static void apply_mode(const char *mode, bool g17, bool g85) {
    while (waitpid(-1, NULL, WNOHANG) > 0) {}
    if (strcmp(mode, "turbo") == 0) {
        log_msg("Red switch UP -> INTERACTIVE DESKTOP (8 cores + X3 unlock + RT vmouse/labwc)");
        apply_cpu_profile(true);
        run_cmd("/usr/local/bin/nx-haptic", "pattern", "switch-up", true);
        run_cmd("/usr/local/bin/nx-rgb", "cyan", NULL, false);
        run_cmd("/usr/local/bin/nx-display", "on", "1400", false);
        run_cmd("/bin/systemctl", "start", "nx-desktop.service", false);
        tune_desktop_rt_bg();
    } else {
        log_msg("Red switch DOWN -> SILENT SERVER (offline CPU6-7, calm schedutil, OLED off)");
        run_cmd("/usr/local/bin/nx-haptic", "pattern", "switch-down", true);
        if (!is_dp_connected()) {
            run_cmd("/bin/systemctl", "stop", "nx-desktop.service", false);
            run_cmd("/usr/local/bin/nx-display", "off", NULL, false);
        }
        apply_cpu_profile(false);
        run_cmd("/usr/local/bin/nx-fan", "auto", NULL, false);
        run_cmd("/usr/local/bin/nx-rgb", "auto", NULL, false);
    }
    write_state(mode, g17, g85);
}

int main(void) {
    signal(SIGTERM, handle_sig);
    signal(SIGINT, handle_sig);
    signal(SIGCHLD, SIG_IGN);

    char chip_path[64];
    find_tlmm_chip(chip_path, sizeof(chip_path));

    int chip_fd = open(chip_path, O_RDONLY);
    if (chip_fd < 0) {
        log_msg("ERROR: failed to open TLMM gpiochip");
        return 1;
    }

    struct gpio_v2_line_request req;
    memset(&req, 0, sizeof(req));
    req.offsets[0] = 17;
    req.offsets[1] = 85;
    req.num_lines = 2;
    snprintf(req.consumer, sizeof(req.consumer), "nx-gamesw");
    req.config.flags = GPIO_V2_LINE_FLAG_INPUT |
                       GPIO_V2_LINE_FLAG_EDGE_RISING |
                       GPIO_V2_LINE_FLAG_EDGE_FALLING;
    req.config.num_attrs = 1;
    req.config.attrs[0].attr.id = GPIO_V2_LINE_ATTR_ID_DEBOUNCE;
    req.config.attrs[0].attr.debounce_period_us = 50000;
    req.config.attrs[0].mask = 0x3;

    if (ioctl(chip_fd, GPIO_V2_GET_LINE_IOCTL, &req) < 0 || req.fd < 0) {
        log_msg("ERROR: GPIO_V2_GET_LINE_IOCTL failed for GPIO 17/85");
        close(chip_fd);
        return 1;
    }
    close(chip_fd);

    struct gpio_v2_line_values vals;
    memset(&vals, 0, sizeof(vals));
    vals.mask = 0x3;
    bool g17 = false, g85 = false;
    if (ioctl(req.fd, GPIO_V2_LINE_GET_VALUES_IOCTL, &vals) == 0) {
        g17 = (vals.bits & 0x1) != 0;
        g85 = (vals.bits & 0x2) != 0;
    }
    char last_mode[16];
    snprintf(last_mode, sizeof(last_mode), "%s", (g85 && !g17) ? "turbo" : "normal");
    apply_cpu_profile(strcmp(last_mode, "turbo") == 0);
    if (strcmp(last_mode, "turbo") == 0) tune_desktop_rt_bg();
    write_state(last_mode, g17, g85);

    char msg[160];
    snprintf(msg, sizeof(msg), "nx-gamesw (C) started on %s (initial mode=%s, gpio17=%d, gpio85=%d)",
             chip_path, last_mode, g17, g85);
    log_msg(msg);

    struct pollfd pfd = { .fd = req.fd, .events = POLLIN };
    while (g_running) {
        int rv = poll(&pfd, 1, 1000);
        if (rv <= 0) continue;
        struct gpio_v2_line_event ev;
        ssize_t n = read(req.fd, &ev, sizeof(ev));
        if (n != (ssize_t)sizeof(ev)) continue;

        bool is_high = (ev.id == GPIO_V2_LINE_EVENT_RISING_EDGE);
        if (ev.offset == 17) g17 = is_high;
        else if (ev.offset == 85) g85 = is_high;
        else continue;

        const char *mode = NULL;
        if (g85 && !g17) mode = "turbo";
        else if (g17 && !g85) mode = "normal";
        else continue;

        if (strcmp(mode, last_mode) != 0) {
            snprintf(last_mode, sizeof(last_mode), "%s", mode);
            apply_mode(mode, g17, g85);
        }
    }

    close(req.fd);
    log_msg("nx-gamesw (C) stopped cleanly");
    return 0;
}
