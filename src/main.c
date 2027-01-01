#include "app.h"
#include "evdev.h"
#include "fbdev.h"
#include "rk_draw.h"

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define SCREEN_SIZE 360
#define TOUCH_NAME "cst816t"
#define VOLUME_STEP 5

static volatile sig_atomic_t exiting;
static lv_color_t draw_pixels[SCREEN_SIZE * SCREEN_SIZE];
static int key_fd = -1;

static void on_signal(int sig)
{
    (void)sig;
    exiting = 1;
}

void app_request_exit(void)
{
    exiting = 1;
}

uint32_t app_now_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint32_t)((uint64_t)now.tv_sec * 1000ULL + (uint64_t)now.tv_nsec / 1000000ULL);
}

static bool open_touch(void)
{
    glob_t devices = {0};
    bool opened = false;
    if (glob("/dev/input/event*", 0, NULL, &devices) == 0) {
        for (size_t i = 0; i < devices.gl_pathc; ++i) {
            char name[64] = {0};
            int fd = open(devices.gl_pathv[i], O_RDONLY | O_CLOEXEC);
            if (fd < 0)
                continue;
            int rc = ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
            close(fd);
            if (rc > 0 && strcmp(name, TOUCH_NAME) == 0) {
                opened = evdev_set_file(devices.gl_pathv[i]);
                break;
            }
        }
    }
    globfree(&devices);
    return opened;
}

static lv_indev_t *g_indev;

static void on_touch_feedback(lv_indev_drv_t *drv, uint8_t event)
{
    (void)drv;
    if (!g_indev)
        return;
    if (event == LV_EVENT_PRESSED || event == LV_EVENT_PRESSING ||
        event == LV_EVENT_RELEASED || event == LV_EVENT_PRESS_LOST) {
        lv_point_t pt;
        lv_indev_get_point(g_indev, &pt);
        ui_on_touch_feedback(event, pt.x, pt.y);
    }
}

static void read_touch(lv_indev_drv_t *drv, lv_indev_data_t *data)
{
    static bool was_pressed;
    static lv_coord_t start_x, start_y;
    data->continue_reading = evdev_read(drv, data);
    if (data->state == LV_INDEV_STATE_PRESSED) {
        if (!was_pressed) {
            start_x = data->point.x;
            start_y = data->point.y;
            rk_travel = 0;
        } else {
            int dx = (int)data->point.x - (int)start_x;
            int dy = (int)data->point.y - (int)start_y;
            int d = (dx < 0 ? -dx : dx) + (dy < 0 ? -dy : dy);
            if (d > rk_travel)
                rk_travel = d;
        }
        was_pressed = true;
    } else {
        was_pressed = false;
    }
}

static void poll_keys(void)
{
    if (key_fd < 0)
        return;
    for (int i = 0; i < 16; ++i) {
        unsigned int code = 0;
        int value = 0;
        int rc = disc_hw_keys_read(key_fd, &code, &value);
        if (rc != 1) {
            if (rc != -EAGAIN && rc != -EINTR) {
                close(key_fd);
                key_fd = -1;
            }
            break;
        }
        if (value != 1)
            continue;

        disc_hw_key key = disc_hw_key_from_code(code);
        if (key == DISC_HW_KEY_POWER) {
            screen_control_toggle();
        } else if (key == DISC_HW_KEY_PLAY) {
            ui_toggle_play_pause();
        } else if (key == DISC_HW_KEY_VOLUME_UP || key == DISC_HW_KEY_VOLUME_DOWN) {
            int cur = (int)player_get_volume();
            cur += (key == DISC_HW_KEY_VOLUME_UP) ? VOLUME_STEP : -VOLUME_STEP;
            if (cur < 0)
                cur = 0;
            if (cur > 100)
                cur = 100;
            player_set_volume((unsigned int)cur);
            ui_show_volume((unsigned int)cur);
        }
    }
}

static int run_app(void)
{
    int result = -1;
    disc_hw_audio *hw_audio = NULL;
    struct fb_var_screeninfo original;

    int fb = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (fb < 0) {
        perror("open /dev/fb0");
        return -1;
    }
    if (ioctl(fb, FBIOGET_VSCREENINFO, &original) < 0) {
        perror("FBIOGET_VSCREENINFO");
        close(fb);
        return -1;
    }
    if (original.xres != SCREEN_SIZE || original.yres != SCREEN_SIZE ||
        original.bits_per_pixel != 32 || original.yres_virtual < 2 * SCREEN_SIZE) {
        fprintf(stderr, "Expected 360x360 32-bit double-buffered framebuffer\n");
        close(fb);
        return -1;
    }
    if (!open_touch()) {
        fprintf(stderr, "Cannot open touch device %s\n", TOUCH_NAME);
        close(fb);
        return -1;
    }

    lv_init();
    fbdev_init();
    if (!fbdev_is_ready()) {
        fprintf(stderr, "Framebuffer page flipping unavailable\n");
        goto cleanup;
    }

    lv_disp_draw_buf_t draw_buf;
    lv_disp_draw_buf_init(&draw_buf, draw_pixels, NULL, SCREEN_SIZE * SCREEN_SIZE);
    lv_disp_drv_t disp;
    lv_disp_drv_init(&disp);
    disp.draw_buf = &draw_buf;
    disp.flush_cb = fbdev_flush;
    disp.hor_res = SCREEN_SIZE;
    disp.ver_res = SCREEN_SIZE;
    disp.rotated = LV_DISP_ROT_180;
    disp.sw_rotate = 1;
    lv_disp_t *disp_obj = lv_disp_drv_register(&disp);
    if (!disp_obj)
        goto cleanup;

    lv_indev_drv_t indev;
    lv_indev_drv_init(&indev);
    indev.type = LV_INDEV_TYPE_POINTER;
    indev.read_cb = read_touch;
    indev.feedback_cb = on_touch_feedback;
    indev.scroll_throw = 5;
    indev.gesture_limit = 26;
    indev.gesture_min_velocity = 1;
    lv_indev_t *indev_obj = lv_indev_drv_register(&indev);
    if (!indev_obj)
        goto cleanup;
    g_indev = indev_obj;

    lv_timer_set_period(_lv_disp_get_refr_timer(disp_obj), 10);
    lv_timer_set_period(indev_obj->driver->read_timer, 10);
    lv_timer_set_period(lv_anim_get_timer(), 10);

    rk_draw_init();
    ui_create();
    lv_refr_now(NULL);

    if (disc_hw_audio_open(&hw_audio, 48000U) == 0) {
        if (!player_init(hw_audio, 65U))
            ui_set_status("DAC init failed");
    } else {
        ui_set_status("DAC init failed");
    }

    key_fd = disc_hw_keys_open();
    screen_control_init();
    if (!backend_start())
        ui_set_status("Backend failed to start");
    else
        backend_refresh_cache();
    wifi_auto_start();

    uint32_t prev_ms = app_now_ms();
    while (!exiting && fbdev_is_ready()) {
        uint32_t now = app_now_ms();
        lv_tick_inc(now - prev_ms);
        prev_ms = now;

        poll_keys();
        wifi_poll();
        backend_poll();
        ui_poll(now);
        if (!screen_control_is_off())
            lv_timer_handler();
        usleep(5000);
    }
    result = fbdev_is_ready() ? 0 : -1;

cleanup:
    player_shutdown();
    if (hw_audio) {
        disc_hw_audio_close(hw_audio);
        hw_audio = NULL;
    }
    backend_stop();
    wifi_close();
    if (key_fd >= 0) {
        close(key_fd);
        key_fd = -1;
    }
    if (screen_control_is_off())
        screen_control_wake();
    evdev_close();
    rk_draw_free();
    fbdev_exit();
    if (ioctl(fb, FBIOPAN_DISPLAY, &original) < 0)
        perror("restore framebuffer");
    close(fb);
    return result;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--version") == 0) {
        puts("BitDisc " BITDISC_VERSION);
        return 0;
    }
    struct sigaction act = {.sa_handler = on_signal};
    sigemptyset(&act.sa_mask);
    sigaction(SIGINT, &act, NULL);
    sigaction(SIGTERM, &act, NULL);
    sigaction(SIGHUP, &act, NULL);
    signal(SIGPIPE, SIG_IGN);
    return run_app() == 0 ? 0 : 1;
}
