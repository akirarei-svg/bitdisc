#include "app.h"

#include <stdio.h>
#include <string.h>

#define SCREEN_DEFAULT_BRIGHTNESS 65U

static bool screen_off;
static bool touch_asleep;
static unsigned int wake_brightness = SCREEN_DEFAULT_BRIGHTNESS;

void screen_control_init(void)
{
    unsigned int percent = 0;
    if (disc_hw_backlight_get(&percent) != 0)
        return;
    if (percent > 0)
        wake_brightness = percent;
    else
        screen_off = true;
}

bool screen_control_is_off(void)
{
    return screen_off;
}

static void screen_sleep(void)
{
    unsigned int percent = 0;
    if (disc_hw_backlight_get(&percent) == 0 && percent > 0)
        wake_brightness = percent;

    int touch_rc = disc_hw_touch_set_awake(0);
    if (touch_rc != 0) {
        fprintf(stderr, "Cannot sleep touch: %s\n", strerror(-touch_rc));
        return;
    }
    touch_asleep = true;

    int screen_rc = disc_hw_screen_set(0);
    if (screen_rc != 0) {
        fprintf(stderr, "Cannot sleep screen: %s\n", strerror(-screen_rc));
        if (disc_hw_touch_set_awake(1) == 0)
            touch_asleep = false;
        return;
    }
    screen_off = true;
}

void screen_control_wake(void)
{
    if (!screen_off) {
        if (touch_asleep && disc_hw_touch_set_awake(1) == 0)
            touch_asleep = false;
        return;
    }

    int screen_rc = disc_hw_screen_set(wake_brightness);
    if (screen_rc != 0) {
        fprintf(stderr, "Cannot wake screen: %s\n", strerror(-screen_rc));
        return;
    }
    screen_off = false;

    for (int i = 0; i < 3; ++i) {
        int touch_rc = disc_hw_touch_set_awake(1);
        if (touch_rc == 0) {
            touch_asleep = false;
            return;
        }
        fprintf(stderr, "Cannot wake touch (try %d): %s\n", i + 1, strerror(-touch_rc));
    }
}

void screen_control_toggle(void)
{
    if (screen_off)
        screen_control_wake();
    else
        screen_sleep();
}
