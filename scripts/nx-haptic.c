/*
 * nx-haptic.c - Instant (<1ms startup) Dual Linear Haptics (AW86927) CLI & Pattern Controller
 * for RedMagic 8 Pro (NX729J)
 *
 * Build: gcc -O2 -Wall -Wextra -o nx-haptic nx-haptic.c -lpthread
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static char g_left[64] = "";
static char g_right[64] = "";

static void find_motors(void) {
    DIR *d = opendir("/dev/input");
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, "event", 5) != 0) continue;
        char p[300], name[128], real_buf[PATH_MAX];
        snprintf(p, sizeof(p), "/sys/class/input/%.32s/device/name", de->d_name);
        int fd = open(p, O_RDONLY);
        if (fd < 0) continue;
        ssize_t n = read(fd, name, sizeof(name) - 1);
        close(fd);
        if (n <= 0) continue;
        name[n] = '\0';
        if (!strstr(name, "aw86927")) continue;
        snprintf(p, sizeof(p), "/sys/class/input/%.32s/device", de->d_name);
        if (!realpath(p, real_buf)) continue;
        if (strstr(real_buf, "994000.i2c"))
            snprintf(g_left, sizeof(g_left), "/dev/input/%.32s", de->d_name);
        else if (strstr(real_buf, "990000.i2c"))
            snprintf(g_right, sizeof(g_right), "/dev/input/%.32s", de->d_name);
    }
    closedir(d);
}

typedef struct {
    const char *path;
    int dur_ms;
    int strength;
} pulse_t;

static void *pulse_fn(void *arg) {
    pulse_t *p = (pulse_t *)arg;
    if (!p->path || !p->path[0]) return NULL;
    int fd = open(p->path, O_RDWR);
    if (fd < 0) return NULL;
    int mag = p->strength * 0xFFFF / 100;
    if (mag < 0) mag = 0;
    if (mag > 0xFFFF) mag = 0xFFFF;

    struct ff_effect eff;
    memset(&eff, 0, sizeof(eff));
    eff.type = FF_RUMBLE;
    eff.id = -1;
    eff.replay.length = (uint16_t)p->dur_ms;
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
        usleep((useconds_t)((p->dur_ms + 30) * 1000));
        ioctl(fd, EVIOCRMFF, eff.id);
    }
    close(fd);
    return NULL;
}

static void pulse_one(const char *path, int dur_ms, int strength) {
    pulse_t p = { path, dur_ms, strength };
    pulse_fn(&p);
}

static void pulse_both(int dur_ms, int strength) {
    pthread_t tl = 0, tr = 0;
    pulse_t pl = { g_left, dur_ms, strength };
    pulse_t pr = { g_right, dur_ms, strength };
    bool has_l = g_left[0] != '\0', has_r = g_right[0] != '\0';
    if (has_l) pthread_create(&tl, NULL, pulse_fn, &pl);
    if (has_r) pthread_create(&tr, NULL, pulse_fn, &pr);
    if (has_l) pthread_join(tl, NULL);
    if (has_r) pthread_join(tr, NULL);
}

int main(int argc, char **argv) {
    find_motors();
    if (argc > 1 && strcmp(argv[1], "status") == 0) {
        printf("{'left': '%s', 'right': '%s'}\n", g_left, g_right);
        return 0;
    }
    if (argc > 1 && strcmp(argv[1], "pattern") == 0) {
        const char *pat = (argc > 2) ? argv[2] : "click";
        if (strcmp(pat, "click") == 0) {
            pulse_both(35, 75);
        } else if (strcmp(pat, "switch-up") == 0) {
            pulse_one(g_left, 45, 65);
            usleep(30000);
            pulse_one(g_right, 75, 90);
        } else if (strcmp(pat, "switch-down") == 0) {
            pulse_one(g_right, 55, 65);
            usleep(30000);
            pulse_one(g_left, 40, 45);
        } else if (strcmp(pat, "sms") == 0) {
            pulse_both(60, 75); usleep(90000); pulse_both(60, 75);
        } else if (strcmp(pat, "otp") == 0) {
            for (int i = 0; i < 3; i++) { pulse_both(45, 85); usleep(70000); }
        } else if (strcmp(pat, "call") == 0) {
            for (int i = 0; i < 3; i++) { pulse_both(180, 95); usleep(140000); }
        } else if (strcmp(pat, "dock") == 0) {
            pulse_one(g_left, 50, 70); pulse_one(g_right, 50, 70); usleep(40000); pulse_both(85, 85);
        } else {
            pulse_both(80, 70);
        }
        printf("OK: pattern=%s\n", pat);
        return 0;
    }
    const char *side = (argc > 1) ? argv[1] : "both";
    int dur = (argc > 2) ? atoi(argv[2]) : 80;
    int strength = (argc > 3) ? atoi(argv[3]) : 70;
    if (strcmp(side, "both") == 0) {
        pulse_both(dur, strength);
        printf("OK: both %dms @ %d%%\n", dur, strength);
    } else if (strcmp(side, "left") == 0) {
        pulse_one(g_left, dur, strength);
        printf("OK: left (%s) %dms @ %d%%\n", g_left, dur, strength);
    } else if (strcmp(side, "right") == 0) {
        pulse_one(g_right, dur, strength);
        printf("OK: right (%s) %dms @ %d%%\n", g_right, dur, strength);
    }
    return 0;
}
