/*
 * nx-vmouse.c - Ultra-lightweight (<1MB RSS) Precision Virtual Trackpad +
 * Dual AW96205 Capacitive Shoulder Triggers Daemon for RedMagic 8 Pro (NX729J)
 *
 * Build: gcc -O2 -Wall -Wextra -o nx-vmouse nx-vmouse.c -lpthread -lm
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <time.h>
#include <unistd.h>

/* Tuning parameters */
#define SUBPIXEL_DIV     16.0
#define BASE_SENSITIVITY 0.72
#define ACCEL_GAIN       0.035
#define MAX_GAIN         2.6
#define MOVE_THRESH_PX   11.0
#define TAP_MAX_TIME     0.26
#define DOUBLE_TAP_WIN   0.25
#define LONG_PRESS_TIME  0.35
#define SCROLL_STEP_PX   32.0
#define MAX_SLOTS        16

#define ORIENTATION_FILE "/etc/nx-vmouse.orient"
#define TRIGGER_CFG_FILE "/etc/nx-triggers.conf"
#define TRIGGER_FW_DIR   "/lib/firmware/aw9620x"
#define TRIGGER_POLL_US  8000 /* 125 Hz (<8ms latency) */

/* AW96205 registers */
#define AW_REG_SCANCTRL0 0x1a00
#define AW_REG_STAT0     0x1a18
#define AW_REG_CMD       0x4408
#define AW_REG_IRQSRC    0x4410
#define AW_REG_IRQEN     0x4414
#define AW_REG_CHIPID    0xff00
#define AW_REG_WST       0xff10

#define AW_MODE_ACTIVE    1
#define AW_MODE_DEEPSLEEP 3

static volatile sig_atomic_t g_running = 1;

static void handle_sig(int sig) {
    (void)sig;
    g_running = 0;
}

static double mono_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void log_msg(const char *msg) {
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    fprintf(stdout, "[%02d:%02d:%02d] %s\n", tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec, msg);
    fflush(stdout);
}

static bool str_contains_ci(const char *hay, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0) return true;
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i]))
            i++;
        if (i == nlen) return true;
    }
    return false;
}

static bool read_file_str(const char *path, char *buf, size_t sz) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    ssize_t n = read(fd, buf, sz - 1);
    close(fd);
    if (n < 0) return false;
    buf[n] = '\0';
    return true;
}

static int read_orientation(void) {
    char buf[32];
    if (read_file_str(ORIENTATION_FILE, buf, sizeof(buf))) {
        int v = atoi(buf);
        if (v == 0 || v == 90 || v == 180 || v == 270) return v;
    }
    return 90;
}

typedef struct {
    bool enabled;
    bool swap;
    bool haptic;
    bool firm_only;
} trigger_cfg_t;

static void read_trigger_cfg(trigger_cfg_t *cfg) {
    cfg->enabled = true;
    cfg->swap = false;
    cfg->haptic = true;
    cfg->firm_only = false;

    char buf[1024];
    if (!read_file_str(TRIGGER_CFG_FILE, buf, sizeof(buf))) return;

    const char *p;
    if ((p = strstr(buf, "\"enabled\"")) && strstr(p, "false") && (!strstr(p, "true") || strstr(p, "false") < strstr(p, "true")))
        cfg->enabled = false;
    if ((p = strstr(buf, "\"swap\""))) {
        const char *t = strstr(p, "true"), *f = strstr(p, "false");
        if (t && (!f || t < f)) cfg->swap = true;
    }
    if ((p = strstr(buf, "\"haptic\""))) {
        const char *t = strstr(p, "true"), *f = strstr(p, "false");
        if (f && (!t || f < t)) cfg->haptic = false;
    }
    if ((p = strstr(buf, "\"stage\"")) && strstr(p, "\"firm\""))
        cfg->firm_only = true;
}

/* ==================== Stereo AW86927 Haptics ==================== */
enum { SIDE_LEFT = 0, SIDE_RIGHT = 1 };

typedef struct {
    char path[64];
    bool present;
    pthread_mutex_t lock;
} haptic_motor_t;

static haptic_motor_t g_motors[2];

static void haptic_init(void) {
    for (int i = 0; i < 2; i++) {
        g_motors[i].present = false;
        pthread_mutex_init(&g_motors[i].lock, NULL);
    }
    DIR *d = opendir("/dev/input");
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, "event", 5) != 0) continue;
        char sys_name[300], name_buf[128], sys_dev[300], real_buf[PATH_MAX];
        snprintf(sys_name, sizeof(sys_name), "/sys/class/input/%.32s/device/name", de->d_name);
        if (!read_file_str(sys_name, name_buf, sizeof(name_buf))) continue;
        if (!str_contains_ci(name_buf, "aw86927")) continue;
        snprintf(sys_dev, sizeof(sys_dev), "/sys/class/input/%.32s/device", de->d_name);
        if (!realpath(sys_dev, real_buf)) continue;
        if (strstr(real_buf, "994000.i2c")) {
            snprintf(g_motors[SIDE_LEFT].path, sizeof(g_motors[SIDE_LEFT].path), "/dev/input/%.32s", de->d_name);
            g_motors[SIDE_LEFT].present = true;
        } else if (strstr(real_buf, "990000.i2c")) {
            snprintf(g_motors[SIDE_RIGHT].path, sizeof(g_motors[SIDE_RIGHT].path), "/dev/input/%.32s", de->d_name);
            g_motors[SIDE_RIGHT].present = true;
        }
    }
    closedir(d);
}

typedef struct {
    int side;
    int duration_ms;
    int strength;
} pulse_args_t;

static void *haptic_pulse_thread(void *arg) {
    pulse_args_t *pa = (pulse_args_t *)arg;
    int side = pa->side;
    int dur = pa->duration_ms;
    int strength = pa->strength;
    free(pa);

    if (side < 0 || side > 1 || !g_motors[side].present) return NULL;
    if (pthread_mutex_trylock(&g_motors[side].lock) != 0) return NULL;

    int fd = open(g_motors[side].path, O_RDWR);
    if (fd >= 0) {
        int mag = strength * 0xFFFF / 100;
        if (mag < 0) mag = 0;
        if (mag > 0xFFFF) mag = 0xFFFF;

        struct ff_effect eff;
        memset(&eff, 0, sizeof(eff));
        eff.type = FF_RUMBLE;
        eff.id = -1;
        eff.replay.length = (uint16_t)dur;
        eff.replay.delay = 0;
        eff.u.rumble.strong_magnitude = (uint16_t)mag;
        eff.u.rumble.weak_magnitude = (uint16_t)mag;

        if (ioctl(fd, EVIOCSFF, &eff) == 0) {
            struct input_event play;
            memset(&play, 0, sizeof(play));
            play.type = EV_FF;
            play.code = (uint16_t)eff.id;
            play.value = 1;
            ssize_t _w = write(fd, &play, sizeof(play));
            (void)_w;
            usleep((useconds_t)((dur + 15) * 1000));
            ioctl(fd, EVIOCRMFF, eff.id);
        }
        close(fd);
    }
    pthread_mutex_unlock(&g_motors[side].lock);
    return NULL;
}

static void haptic_tick(int side, int duration_ms, int strength) {
    if (side < 0 || side > 1 || !g_motors[side].present) {
        if (g_motors[SIDE_LEFT].present) side = SIDE_LEFT;
        else if (g_motors[SIDE_RIGHT].present) side = SIDE_RIGHT;
        else return;
    }
    pulse_args_t *pa = malloc(sizeof(*pa));
    if (!pa) return;
    pa->side = side;
    pa->duration_ms = duration_ms;
    pa->strength = strength;
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 64 * 1024);
    if (pthread_create(&th, &attr, haptic_pulse_thread, pa) != 0) free(pa);
    pthread_attr_destroy(&attr);
}

/* ==================== Virtual Mouse (uinput) ==================== */
typedef struct {
    int fd;
    pthread_mutex_t lock;
    bool touch_left;
    bool trig_left;
    bool left_emitted;
    bool right_emitted;
} vmouse_t;

static vmouse_t g_vm;

static void vm_emit_unlocked(uint16_t type, uint16_t code, int32_t val) {
    struct input_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = type;
    ev.code = code;
    ev.value = val;
    ssize_t _w = write(g_vm.fd, &ev, sizeof(ev));
    (void)_w;
}

static void vm_sync_unlocked(void) {
    vm_emit_unlocked(EV_SYN, SYN_REPORT, 0);
}

static void vm_update_left_unlocked(void) {
    bool want = g_vm.touch_left || g_vm.trig_left;
    if (want != g_vm.left_emitted) {
        g_vm.left_emitted = want;
        vm_emit_unlocked(EV_KEY, BTN_LEFT, want ? 1 : 0);
        vm_sync_unlocked();
    }
}

static bool vm_init(void) {
    pthread_mutex_init(&g_vm.lock, NULL);
    g_vm.fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (g_vm.fd < 0) return false;

    ioctl(g_vm.fd, UI_SET_EVBIT, EV_KEY);
    ioctl(g_vm.fd, UI_SET_KEYBIT, BTN_LEFT);
    ioctl(g_vm.fd, UI_SET_KEYBIT, BTN_RIGHT);
    ioctl(g_vm.fd, UI_SET_KEYBIT, BTN_MIDDLE);
    ioctl(g_vm.fd, UI_SET_EVBIT, EV_REL);
    ioctl(g_vm.fd, UI_SET_RELBIT, REL_X);
    ioctl(g_vm.fd, UI_SET_RELBIT, REL_Y);
    ioctl(g_vm.fd, UI_SET_RELBIT, REL_WHEEL);
    ioctl(g_vm.fd, UI_SET_RELBIT, REL_HWHEEL);

    struct uinput_setup usetup;
    memset(&usetup, 0, sizeof(usetup));
    usetup.id.bustype = BUS_VIRTUAL;
    usetup.id.vendor = 0x1234;
    usetup.id.product = 0x5678;
    usetup.id.version = 1;
    snprintf(usetup.name, sizeof(usetup.name), "NX729J Virtual Trackpad");

    if (ioctl(g_vm.fd, UI_DEV_SETUP, &usetup) < 0 || ioctl(g_vm.fd, UI_DEV_CREATE) < 0) {
        close(g_vm.fd);
        g_vm.fd = -1;
        return false;
    }
    return true;
}

static void vm_move(int dx, int dy) {
    if (!dx && !dy) return;
    pthread_mutex_lock(&g_vm.lock);
    if (dx) vm_emit_unlocked(EV_REL, REL_X, dx);
    if (dy) vm_emit_unlocked(EV_REL, REL_Y, dy);
    vm_sync_unlocked();
    pthread_mutex_unlock(&g_vm.lock);
}

static void vm_scroll(int dy_steps, int dx_steps) {
    if (!dy_steps && !dx_steps) return;
    pthread_mutex_lock(&g_vm.lock);
    if (dy_steps) vm_emit_unlocked(EV_REL, REL_WHEEL, dy_steps);
    if (dx_steps) vm_emit_unlocked(EV_REL, REL_HWHEEL, dx_steps);
    vm_sync_unlocked();
    pthread_mutex_unlock(&g_vm.lock);
}

static void vm_set_touch_left(bool down) {
    pthread_mutex_lock(&g_vm.lock);
    g_vm.touch_left = down;
    vm_update_left_unlocked();
    pthread_mutex_unlock(&g_vm.lock);
}

static void vm_set_trig_left(bool down) {
    pthread_mutex_lock(&g_vm.lock);
    g_vm.trig_left = down;
    vm_update_left_unlocked();
    pthread_mutex_unlock(&g_vm.lock);
}

static void vm_set_trig_right(bool down) {
    pthread_mutex_lock(&g_vm.lock);
    if (down != g_vm.right_emitted) {
        g_vm.right_emitted = down;
        vm_emit_unlocked(EV_KEY, BTN_RIGHT, down ? 1 : 0);
        vm_sync_unlocked();
    }
    pthread_mutex_unlock(&g_vm.lock);
}

static void vm_click(uint16_t btn) {
    pthread_mutex_lock(&g_vm.lock);
    vm_emit_unlocked(EV_KEY, btn, 1);
    vm_sync_unlocked();
    vm_emit_unlocked(EV_KEY, btn, 0);
    vm_sync_unlocked();
    pthread_mutex_unlock(&g_vm.lock);
}

static void vm_close(void) {
    if (g_vm.fd < 0) return;
    pthread_mutex_lock(&g_vm.lock);
    g_vm.touch_left = false;
    g_vm.trig_left = false;
    vm_update_left_unlocked();
    if (g_vm.right_emitted) {
        g_vm.right_emitted = false;
        vm_emit_unlocked(EV_KEY, BTN_RIGHT, 0);
        vm_sync_unlocked();
    }
    ioctl(g_vm.fd, UI_DEV_DESTROY);
    close(g_vm.fd);
    g_vm.fd = -1;
    pthread_mutex_unlock(&g_vm.lock);
}

/* ==================== Dual AW96205 Capacitive Shoulder Triggers ==================== */
typedef struct {
    bool active;
    int side;
    int bus;
    uint16_t addr;
    int fd;
    bool pressed;
    const char *reg_bin;
} aw_chip_t;

static aw_chip_t g_chips[2];
static trigger_cfg_t g_tcfg;
static pthread_t g_trig_thread;
static bool g_trig_thread_started = false;

static int i2c_rd32(int fd, uint16_t addr, uint16_t reg, uint32_t *out) {
    uint8_t wbuf[2] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xff) };
    uint8_t rbuf[4] = { 0 };
    struct i2c_msg msgs[2] = {
        { .addr = addr, .flags = 0, .len = 2, .buf = wbuf },
        { .addr = addr, .flags = I2C_M_RD, .len = 4, .buf = rbuf },
    };
    struct i2c_rdwr_ioctl_data data = { .msgs = msgs, .nmsgs = 2 };
    if (ioctl(fd, I2C_RDWR, &data) < 0) return -1;
    *out = ((uint32_t)rbuf[0] << 24) | ((uint32_t)rbuf[1] << 16) | ((uint32_t)rbuf[2] << 8) | rbuf[3];
    return 0;
}

static int i2c_wr32(int fd, uint16_t addr, uint16_t reg, uint32_t val) {
    uint8_t wbuf[6] = {
        (uint8_t)(reg >> 8), (uint8_t)(reg & 0xff),
        (uint8_t)(val >> 24), (uint8_t)(val >> 16), (uint8_t)(val >> 8), (uint8_t)(val & 0xff)
    };
    struct i2c_msg msg = { .addr = addr, .flags = 0, .len = 6, .buf = wbuf };
    struct i2c_rdwr_ioctl_data data = { .msgs = &msg, .nmsgs = 1 };
    return ioctl(fd, I2C_RDWR, &data) < 0 ? -1 : 0;
}

static bool aw_init_chip(aw_chip_t *c) {
    char devpath[32];
    snprintf(devpath, sizeof(devpath), "/dev/i2c-%d", c->bus);
    c->fd = open(devpath, O_RDWR);
    if (c->fd < 0) return false;

    i2c_wr32(c->fd, c->addr, AW_REG_WST, 1);
    usleep(10000);

    uint32_t chip_id = 0;
    if (i2c_rd32(c->fd, c->addr, AW_REG_CHIPID, &chip_id) < 0) {
        close(c->fd);
        c->fd = -1;
        return false;
    }

    uint32_t irqen = 0x06;
    FILE *fp = fopen(c->reg_bin, "rb");
    if (fp) {
        uint8_t buf[2048];
        size_t n = fread(buf, 1, sizeof(buf), fp);
        fclose(fp);
        if (n >= 64) {
            uint32_t cnt = (uint32_t)buf[0x3c] | ((uint32_t)buf[0x3d] << 8) |
                           ((uint32_t)buf[0x3e] << 16) | ((uint32_t)buf[0x3f] << 24);
            for (uint32_t i = 0; i < cnt && (64 + (i + 1) * 6) <= n; i++) {
                const uint8_t *e = buf + 64 + i * 6;
                uint16_t reg = (uint16_t)e[0] | ((uint16_t)e[1] << 8);
                uint32_t val = (uint32_t)e[2] | ((uint32_t)e[3] << 8) |
                               ((uint32_t)e[4] << 16) | ((uint32_t)e[5] << 24);
                if (reg == AW_REG_IRQEN) {
                    irqen = val;
                    continue;
                }
                i2c_wr32(c->fd, c->addr, reg, val);
            }
        }
    }

    i2c_wr32(c->fd, c->addr, AW_REG_CMD, AW_MODE_ACTIVE);
    i2c_wr32(c->fd, c->addr, AW_REG_IRQEN, irqen);
    uint32_t scan = 0;
    if (i2c_rd32(c->fd, c->addr, AW_REG_SCANCTRL0, &scan) == 0)
        i2c_wr32(c->fd, c->addr, AW_REG_SCANCTRL0, scan | 0xff00);
    usleep(120000);
    uint32_t dummy = 0;
    i2c_rd32(c->fd, c->addr, AW_REG_IRQSRC, &dummy);

    c->pressed = false;
    c->active = true;
    return true;
}

static void *triggers_loop(void *arg) {
    (void)arg;
    uint32_t mask = g_tcfg.firm_only ? 0x0100u : 0x0101u;
    while (g_running) {
        for (int i = 0; i < 2; i++) {
            if (!g_chips[i].active) continue;
            uint32_t stat0 = 0;
            if (i2c_rd32(g_chips[i].fd, g_chips[i].addr, AW_REG_STAT0, &stat0) == 0) {
                bool pressed = (stat0 & mask) != 0;
                if (pressed != g_chips[i].pressed) {
                    g_chips[i].pressed = pressed;
                    bool is_left_btn = (g_chips[i].side == SIDE_LEFT) ? !g_tcfg.swap : g_tcfg.swap;
                    if (is_left_btn) vm_set_trig_left(pressed);
                    else vm_set_trig_right(pressed);
                    if (g_tcfg.haptic) {
                        if (pressed) haptic_tick(g_chips[i].side, 16, 75);
                        else haptic_tick(g_chips[i].side, 9, 38);
                    }
                }
            }
        }
        usleep(TRIGGER_POLL_US);
    }
    return NULL;
}

static void triggers_start(void) {
    memset(g_chips, 0, sizeof(g_chips));
    g_chips[SIDE_LEFT].fd = -1;
    g_chips[SIDE_RIGHT].fd = -1;
    if (!g_tcfg.enabled) {
        log_msg("triggers: disabled by /etc/nx-triggers.conf");
        return;
    }
    DIR *d = opendir("/sys/bus/i2c/devices");
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, "i2c-", 4) != 0) continue;
        int bus = atoi(de->d_name + 4);
        char p[300], real_buf[PATH_MAX];
        snprintf(p, sizeof(p), "/sys/bus/i2c/devices/%.32s", de->d_name);
        if (!realpath(p, real_buf)) continue;
        if (strstr(real_buf, "880000.i2c")) {
            g_chips[SIDE_LEFT].side = SIDE_LEFT;
            g_chips[SIDE_LEFT].bus = bus;
            g_chips[SIDE_LEFT].addr = 0x12;
            g_chips[SIDE_LEFT].reg_bin = TRIGGER_FW_DIR "/aw9620x_reg_1.bin";
            aw_init_chip(&g_chips[SIDE_LEFT]);
        } else if (strstr(real_buf, "98c000.i2c")) {
            g_chips[SIDE_RIGHT].side = SIDE_RIGHT;
            g_chips[SIDE_RIGHT].bus = bus;
            g_chips[SIDE_RIGHT].addr = 0x13;
            g_chips[SIDE_RIGHT].reg_bin = TRIGGER_FW_DIR "/aw9620x_reg_0.bin";
            aw_init_chip(&g_chips[SIDE_RIGHT]);
        }
    }
    closedir(d);

    if (g_chips[SIDE_LEFT].active || g_chips[SIDE_RIGHT].active) {
        char msg[160];
        snprintf(msg, sizeof(msg), "triggers: AW96205 active (L=%d R=%d) swap=%d stage=%s haptic=%d",
                 g_chips[SIDE_LEFT].active, g_chips[SIDE_RIGHT].active,
                 g_tcfg.swap, g_tcfg.firm_only ? "firm" : "any", g_tcfg.haptic);
        log_msg(msg);
        if (pthread_create(&g_trig_thread, NULL, triggers_loop, NULL) == 0)
            g_trig_thread_started = true;
    }
}

static void triggers_stop(void) {
    if (g_trig_thread_started) {
        pthread_join(g_trig_thread, NULL);
        g_trig_thread_started = false;
    }
    for (int i = 0; i < 2; i++) {
        if (g_chips[i].fd >= 0) {
            i2c_wr32(g_chips[i].fd, g_chips[i].addr, AW_REG_CMD, AW_MODE_DEEPSLEEP);
            close(g_chips[i].fd);
            g_chips[i].fd = -1;
            g_chips[i].active = false;
        }
    }
}

/* ==================== Touchscreen Discovery & Gesture Loop ==================== */
static bool find_touchscreen(char *out, size_t sz) {
    DIR *d = opendir("/dev/input");
    if (!d) return false;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, "event", 5) != 0) continue;
        char sys_name[300], name_buf[128];
        snprintf(sys_name, sizeof(sys_name), "/sys/class/input/%.32s/device/name", de->d_name);
        if (read_file_str(sys_name, name_buf, sizeof(name_buf)) && str_contains_ci(name_buf, "Goodix Berlin")) {
            snprintf(out, sz, "/dev/input/%.32s", de->d_name);
            closedir(d);
            return true;
        }
    }
    closedir(d);
    return false;
}

static void rotate_delta(double dx_raw, double dy_raw, int orient, double *dx_out, double *dy_out) {
    double dx = dx_raw / SUBPIXEL_DIV;
    double dy = dy_raw / SUBPIXEL_DIV;
    if (orient == 270) { *dx_out = -dy; *dy_out = dx; }
    else if (orient == 90) { *dx_out = dy; *dy_out = -dx; }
    else if (orient == 180) { *dx_out = -dx; *dy_out = -dy; }
    else { *dx_out = dx; *dy_out = dy; }
}

typedef struct {
    int id;
    int x, y;
    bool fresh;
} mt_slot_t;

enum {
    ST_IDLE = 0,
    ST_ONE_MAYBE_TAP,
    ST_ONE_MOVE,
    ST_TAP_DRAG_HOLD,
    ST_LONG_DRAG,
    ST_TWO_MAYBE_TAP,
    ST_TWO_SCROLL,
    ST_THREE_DRAG
};

int main(void) {
    signal(SIGTERM, handle_sig);
    signal(SIGINT, handle_sig);

    char ts_dev[64];
    if (!find_touchscreen(ts_dev, sizeof(ts_dev))) {
        log_msg("ERROR: Goodix touchscreen not found");
        return 1;
    }

    int orient = read_orientation();
    read_trigger_cfg(&g_tcfg);
    haptic_init();
    if (!vm_init()) {
        log_msg("ERROR: failed to initialize /dev/uinput");
        return 1;
    }
    triggers_start();

    int ts_fd = open(ts_dev, O_RDONLY | O_NONBLOCK);
    if (ts_fd < 0) {
        log_msg("ERROR: failed to open touchscreen");
        triggers_stop();
        vm_close();
        return 1;
    }
    ioctl(ts_fd, EVIOCGRAB, 1);

    char start_msg[192];
    snprintf(start_msg, sizeof(start_msg),
             "nx-vmouse (C) started: grabbed %s -> uinput (orient=%d, motors L=%d R=%d)",
             ts_dev, orient, g_motors[SIDE_LEFT].present, g_motors[SIDE_RIGHT].present);
    log_msg(start_msg);

    mt_slot_t slots[MAX_SLOTS];
    for (int i = 0; i < MAX_SLOTS; i++) {
        slots[i].id = -1;
        slots[i].x = slots[i].y = 0;
        slots[i].fresh = false;
    }
    int cur_slot = 0;
    int state = ST_IDLE;
    double gesture_start_t = 0.0, last_single_tap_t = 0.0;
    int max_fingers = 0;
    bool tap_drag_moved = false;
    double acc_x = 0.0, acc_y = 0.0, scroll_acc_x = 0.0, scroll_acc_y = 0.0;
    double prev_cx = 0.0, prev_cy = 0.0, start_cx = 0.0, start_cy = 0.0;

    struct input_event evs[128];

    while (g_running) {
        double timeout_s = 0.5;
        if (state == ST_ONE_MAYBE_TAP) {
            double rem = LONG_PRESS_TIME - (mono_sec() - gesture_start_t);
            timeout_s = rem > 0.005 ? rem : 0.005;
        }
        struct timeval tv;
        tv.tv_sec = (time_t)timeout_s;
        tv.tv_usec = (suseconds_t)((timeout_s - (double)tv.tv_sec) * 1e6);

        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(ts_fd, &rfds);
        int rv = select(ts_fd + 1, &rfds, NULL, NULL, &tv);
        double now = mono_sec();

        if (rv == 0) {
            if (state == ST_ONE_MAYBE_TAP && (now - gesture_start_t) >= LONG_PRESS_TIME) {
                state = ST_LONG_DRAG;
                vm_set_touch_left(true);
                haptic_tick(SIDE_LEFT, 22, 75);
            }
            continue;
        }
        if (rv < 0) {
            if (errno == EINTR) continue;
            break;
        }

        ssize_t nbytes = read(ts_fd, evs, sizeof(evs));
        if (nbytes <= 0) continue;
        int n = (int)(nbytes / (ssize_t)sizeof(struct input_event));

        for (int i = 0; i < n; i++) {
            uint16_t etype = evs[i].type, code = evs[i].code;
            int32_t val = evs[i].value;

            if (etype == EV_ABS) {
                if (code == ABS_MT_SLOT) {
                    if (val >= 0 && val < MAX_SLOTS) cur_slot = val;
                } else if (code == ABS_MT_TRACKING_ID) {
                    slots[cur_slot].id = val;
                    if (val != -1) slots[cur_slot].fresh = true;
                } else if (code == ABS_MT_POSITION_X) {
                    slots[cur_slot].x = val;
                } else if (code == ABS_MT_POSITION_Y) {
                    slots[cur_slot].y = val;
                }
            } else if (etype == EV_SYN && code == SYN_REPORT) {
                int cnt = 0;
                double cx = 0.0, cy = 0.0;
                bool any_fresh = false;
                for (int s = 0; s < MAX_SLOTS; s++) {
                    if (slots[s].id != -1) {
                        cnt++;
                        cx += slots[s].x;
                        cy += slots[s].y;
                        if (slots[s].fresh) {
                            any_fresh = true;
                            slots[s].fresh = false;
                        }
                    }
                }
                if (cnt == 0) {
                    double dur = now - gesture_start_t;
                    if (state == ST_ONE_MAYBE_TAP && max_fingers == 1 && dur <= TAP_MAX_TIME) {
                        vm_click(BTN_LEFT);
                        last_single_tap_t = now;
                    } else if (state == ST_TAP_DRAG_HOLD) {
                        vm_set_touch_left(false);
                        if (!tap_drag_moved && dur <= 0.22) last_single_tap_t = 0.0;
                    } else if (state == ST_LONG_DRAG || state == ST_THREE_DRAG) {
                        vm_set_touch_left(false);
                    } else if (state == ST_TWO_MAYBE_TAP && max_fingers == 2 && dur <= 0.30) {
                        vm_click(BTN_RIGHT);
                        haptic_tick(SIDE_RIGHT, 16, 60);
                    }
                    state = ST_IDLE;
                    max_fingers = 0;
                    acc_x = acc_y = scroll_acc_x = scroll_acc_y = 0.0;
                    continue;
                }

                cx /= cnt;
                cy /= cnt;

                if (state == ST_IDLE) {
                    gesture_start_t = now;
                    max_fingers = cnt;
                    start_cx = prev_cx = cx;
                    start_cy = prev_cy = cy;
                    acc_x = acc_y = scroll_acc_x = scroll_acc_y = 0.0;
                    if (cnt >= 3) {
                        state = ST_THREE_DRAG;
                        vm_set_touch_left(true);
                        haptic_tick(SIDE_LEFT, 18, 70);
                    } else if (cnt == 2) {
                        state = ST_TWO_MAYBE_TAP;
                    } else if ((now - last_single_tap_t) <= DOUBLE_TAP_WIN) {
                        state = ST_TAP_DRAG_HOLD;
                        tap_drag_moved = false;
                        vm_set_touch_left(true);
                        haptic_tick(SIDE_LEFT, 16, 65);
                    } else {
                        state = ST_ONE_MAYBE_TAP;
                    }
                    continue;
                }

                if (cnt > max_fingers) {
                    max_fingers = cnt;
                    prev_cx = start_cx = cx;
                    prev_cy = start_cy = cy;
                    if (cnt >= 3 && state != ST_THREE_DRAG) {
                        state = ST_THREE_DRAG;
                        vm_set_touch_left(true);
                        haptic_tick(SIDE_LEFT, 18, 70);
                    } else if (cnt == 2 && (state == ST_ONE_MAYBE_TAP || state == ST_ONE_MOVE)) {
                        state = ST_TWO_MAYBE_TAP;
                        scroll_acc_x = scroll_acc_y = 0.0;
                    }
                    continue;
                }

                if (any_fresh) {
                    prev_cx = cx;
                    prev_cy = cy;
                    continue;
                }

                double dx_raw = cx - prev_cx;
                double dy_raw = cy - prev_cy;
                prev_cx = cx;
                prev_cy = cy;
                if (fabs(dx_raw) > 2500.0 || fabs(dy_raw) > 2500.0) continue;

                double dx, dy, sdx, sdy;
                rotate_delta(dx_raw, dy_raw, orient, &dx, &dy);
                rotate_delta(cx - start_cx, cy - start_cy, orient, &sdx, &sdy);
                double dist_from_start = hypot(sdx, sdy);

                if (state == ST_ONE_MAYBE_TAP && dist_from_start >= MOVE_THRESH_PX)
                    state = ST_ONE_MOVE;
                else if (state == ST_TWO_MAYBE_TAP && dist_from_start >= MOVE_THRESH_PX + 3.0)
                    state = ST_TWO_SCROLL;
                else if (state == ST_TAP_DRAG_HOLD && dist_from_start >= 6.0)
                    tap_drag_moved = true;

                if (state == ST_ONE_MOVE || state == ST_TAP_DRAG_HOLD ||
                    state == ST_LONG_DRAG || state == ST_THREE_DRAG) {
                    double speed = hypot(dx, dy);
                    double gain = BASE_SENSITIVITY + speed * ACCEL_GAIN;
                    if (gain > MAX_GAIN) gain = MAX_GAIN;
                    acc_x += dx * gain;
                    acc_y += dy * gain;
                    int mx = (int)acc_x;
                    int my = (int)acc_y;
                    if (mx || my) {
                        acc_x -= mx;
                        acc_y -= my;
                        vm_move(mx, my);
                    }
                } else if (state == ST_TWO_SCROLL) {
                    scroll_acc_y += dy;
                    scroll_acc_x += dx;
                    int sy = (int)(scroll_acc_y / SCROLL_STEP_PX);
                    int sx = (int)(scroll_acc_x / SCROLL_STEP_PX);
                    if (sy || sx) {
                        scroll_acc_y -= sy * SCROLL_STEP_PX;
                        scroll_acc_x -= sx * SCROLL_STEP_PX;
                        vm_scroll(sy, -sx);
                    }
                }
            }
        }
    }

    triggers_stop();
    ioctl(ts_fd, EVIOCGRAB, 0);
    close(ts_fd);
    vm_close();
    log_msg("nx-vmouse (C) stopped cleanly (AW96205 in deep sleep)");
    return 0;
}
