#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define DEBOUNCE_MS 140
#define PEN_UP_EXTRA_MS 20
#define MAX_BOUNCE_MM 45.0

static volatile sig_atomic_t running = 1;

static void handle_sig(int sig) {
    (void)sig;
    running = 0;
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static int test_bit(int bit, const unsigned char *array) {
    return (array[bit / 8] >> (bit % 8)) & 1;
}

static void emit(int fd, uint16_t type, uint16_t code, int32_t value) {
    struct input_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = type;
    ev.code = code;
    ev.value = value;
    (void)write(fd, &ev, sizeof(ev));
}

static int find_stylus_fd(void) {
    DIR *dir = opendir("/dev/input");
    if (!dir) return -1;

    struct dirent *ent;
    char path[280];
    while ((ent = readdir(dir)) != NULL) {
        if (strncmp(ent->d_name, "event", 5) != 0) continue;
        snprintf(path, sizeof(path), "/dev/input/%s", ent->d_name);

        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;

        char name[256] = {0};
        ioctl(fd, EVIOCGNAME(sizeof(name)), name);
        if (strstr(name, "Stabilized Stylus") != NULL) {
            close(fd);
            continue;
        }

        unsigned char ev_bits[(EV_MAX + 7) / 8] = {0};
        unsigned char key_bits[(KEY_MAX + 7) / 8] = {0};
        unsigned char abs_bits[(ABS_MAX + 7) / 8] = {0};

        if (ioctl(fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits) >= 0 &&
            test_bit(EV_KEY, ev_bits) && test_bit(EV_ABS, ev_bits) &&
            ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) >= 0 &&
            ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs_bits)), abs_bits) >= 0) {
            if (test_bit(BTN_TOOL_PEN, key_bits) &&
                test_bit(BTN_TOUCH, key_bits) &&
                test_bit(ABS_X, abs_bits) &&
                test_bit(ABS_Y, abs_bits)) {
                closedir(dir);
                return fd;
            }
        }
        close(fd);
    }
    closedir(dir);
    return -1;
}

int main(void) {
    signal(SIGINT, handle_sig);
    signal(SIGTERM, handle_sig);

    int src_fd = -1;
    while (running && src_fd < 0) {
        src_fd = find_stylus_fd();
        if (src_fd < 0) sleep(1);
    }
    if (src_fd < 0) return 1;

    int ui_fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (ui_fd < 0) {
        perror("open /dev/uinput");
        close(src_fd);
        return 1;
    }

    ioctl(ui_fd, UI_SET_EVBIT, EV_KEY);
    ioctl(ui_fd, UI_SET_EVBIT, EV_ABS);
    ioctl(ui_fd, UI_SET_PROPBIT, INPUT_PROP_DIRECT);

    int keys[] = {BTN_TOOL_PEN, BTN_TOOL_RUBBER, BTN_TOUCH, BTN_STYLUS, BTN_STYLUS2};
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        ioctl(ui_fd, UI_SET_KEYBIT, keys[i]);
    }

    unsigned char abs_bits[(ABS_MAX + 7) / 8] = {0};
    ioctl(src_fd, EVIOCGBIT(EV_ABS, sizeof(abs_bits)), abs_bits);

    struct input_absinfo x_info = {0}, p_info = {0};
    int has_pressure = 0;

    for (int code = 0; code < ABS_CNT; code++) {
        if (!test_bit(code, abs_bits)) continue;
        struct input_absinfo info;
        if (ioctl(src_fd, EVIOCGABS(code), &info) < 0) continue;

        ioctl(ui_fd, UI_SET_ABSBIT, code);
        struct uinput_abs_setup abs_setup;
        memset(&abs_setup, 0, sizeof(abs_setup));
        abs_setup.code = (uint16_t)code;
        abs_setup.absinfo = info;
        ioctl(ui_fd, UI_ABS_SETUP, &abs_setup);

        if (code == ABS_X) x_info = info;
        if (code == ABS_PRESSURE) {
            p_info = info;
            has_pressure = 1;
        }
    }

    struct uinput_setup usetup;
    memset(&usetup, 0, sizeof(usetup));
    ioctl(src_fd, EVIOCGID, &usetup.id);
    snprintf(usetup.name, UINPUT_MAX_NAME_SIZE, "Pixel Slate Stabilized Stylus");

    if (ioctl(ui_fd, UI_DEV_SETUP, &usetup) < 0 || ioctl(ui_fd, UI_DEV_CREATE) < 0) {
        perror("uinput create");
        close(ui_fd);
        close(src_fd);
        return 1;
    }

    if (ioctl(src_fd, EVIOCGRAB, 1) < 0) {
        perror("EVIOCGRAB");
        ioctl(ui_fd, UI_DEV_DESTROY);
        close(ui_fd);
        close(src_fd);
        return 1;
    }

    int32_t default_pressure = has_pressure ? (p_info.maximum / 2) : 1024;
    int32_t last_valid_pressure = default_pressure;
    double max_bounce_dist = (x_info.resolution > 0)
        ? (MAX_BOUNCE_MM * x_info.resolution)
        : ((double)(x_info.maximum - x_info.minimum) * 0.17);

    int virt_pen = 0, virt_touch = 0;
    int32_t cur_x = 0, cur_y = 0, last_touch_x = 0, last_touch_y = 0;
    uint64_t pending_touch_up = 0, pending_pen_up = 0;

    struct pollfd pfd = {.fd = src_fd, .events = POLLIN};
    struct input_event evs[64];

    while (running) {
        int ret = poll(&pfd, 1, 5);
        uint64_t t = now_ms();

        if (ret > 0 && (pfd.revents & POLLIN)) {
            ssize_t n = read(src_fd, evs, sizeof(evs));
            int count = (n > 0) ? (int)(n / (ssize_t)sizeof(struct input_event)) : 0;
            int wrote_any = 0;

            for (int i = 0; i < count; i++) {
                struct input_event *ev = &evs[i];
                if (ev->type == EV_MSC) continue;

                if (ev->type == EV_ABS) {
                    if (ev->code == ABS_X) cur_x = ev->value;
                    else if (ev->code == ABS_Y) cur_y = ev->value;
                }

                if (pending_touch_up > 0 && ev->type == EV_ABS) continue;

                if (ev->type == EV_SYN) {
                    if (wrote_any) {
                        emit(ui_fd, EV_SYN, SYN_REPORT, 0);
                        wrote_any = 0;
                    }
                    continue;
                }

                if (ev->type == EV_KEY && ev->code == BTN_TOOL_PEN) {
                    if (ev->value == 1) {
                        pending_pen_up = 0;
                        if (!virt_pen) {
                            emit(ui_fd, EV_KEY, BTN_TOOL_PEN, 1);
                            virt_pen = 1;
                            wrote_any = 1;
                        }
                    } else {
                        if (virt_touch && pending_touch_up == 0) pending_touch_up = t;
                        if (virt_pen && pending_pen_up == 0) pending_pen_up = t;
                    }
                    continue;
                }

                if (ev->type == EV_KEY && ev->code == BTN_TOUCH) {
                    if (ev->value == 1) {
                        pending_pen_up = 0;
                        if (pending_touch_up > 0) {
                            double dist = hypot((double)(cur_x - last_touch_x),
                                                (double)(cur_y - last_touch_y));
                            if (dist <= max_bounce_dist) {
                                pending_touch_up = 0;
                                emit(ui_fd, EV_ABS, ABS_X, cur_x);
                                emit(ui_fd, EV_ABS, ABS_Y, cur_y);
                                emit(ui_fd, EV_ABS, ABS_PRESSURE, last_valid_pressure);
                                last_touch_x = cur_x;
                                last_touch_y = cur_y;
                                wrote_any = 1;
                                continue;
                            } else {
                                emit(ui_fd, EV_ABS, ABS_PRESSURE, 0);
                                emit(ui_fd, EV_KEY, BTN_TOUCH, 0);
                                emit(ui_fd, EV_SYN, SYN_REPORT, 0);
                                virt_touch = 0;
                                pending_touch_up = 0;
                            }
                        }
                        if (!virt_pen) {
                            emit(ui_fd, EV_KEY, BTN_TOOL_PEN, 1);
                            virt_pen = 1;
                        }
                        emit(ui_fd, EV_ABS, ABS_X, cur_x);
                        emit(ui_fd, EV_ABS, ABS_Y, cur_y);
                        emit(ui_fd, EV_KEY, BTN_TOUCH, 1);
                        virt_touch = 1;
                        last_touch_x = cur_x;
                        last_touch_y = cur_y;
                        wrote_any = 1;
                    } else {
                        if (virt_touch && pending_touch_up == 0) pending_touch_up = t;
                    }
                    continue;
                }

                if (virt_touch && ev->type == EV_ABS && (ev->code == ABS_X || ev->code == ABS_Y)) {
                    last_touch_x = cur_x;
                    last_touch_y = cur_y;
                }

                if (ev->type == EV_ABS && ev->code == ABS_PRESSURE) {
                    if (ev->value > 0) {
                        last_valid_pressure = ev->value;
                        emit(ui_fd, EV_ABS, ABS_PRESSURE, ev->value);
                    } else if (virt_touch) {
                        emit(ui_fd, EV_ABS, ABS_PRESSURE, last_valid_pressure);
                    } else {
                        emit(ui_fd, EV_ABS, ABS_PRESSURE, 0);
                    }
                    wrote_any = 1;
                    continue;
                }

                emit(ui_fd, ev->type, ev->code, ev->value);
                wrote_any = 1;
            }
        }

        if (pending_touch_up > 0 && (t - pending_touch_up) >= DEBOUNCE_MS) {
            emit(ui_fd, EV_ABS, ABS_PRESSURE, 0);
            emit(ui_fd, EV_KEY, BTN_TOUCH, 0);
            emit(ui_fd, EV_SYN, SYN_REPORT, 0);
            virt_touch = 0;
            pending_touch_up = 0;
        }

        if (pending_pen_up > 0 && (t - pending_pen_up) >= (DEBOUNCE_MS + PEN_UP_EXTRA_MS)) {
            if (virt_touch) {
                emit(ui_fd, EV_ABS, ABS_PRESSURE, 0);
                emit(ui_fd, EV_KEY, BTN_TOUCH, 0);
                virt_touch = 0;
                pending_touch_up = 0;
            }
            emit(ui_fd, EV_KEY, BTN_TOOL_PEN, 0);
            emit(ui_fd, EV_SYN, SYN_REPORT, 0);
            virt_pen = 0;
            pending_pen_up = 0;
        }
    }

    ioctl(src_fd, EVIOCGRAB, 0);
    ioctl(ui_fd, UI_DEV_DESTROY);
    close(ui_fd);
    close(src_fd);
    return 0;
}
