#ifndef BITDISC_RK_DRAW_H
#define BITDISC_RK_DRAW_H

#include "lvgl/lvgl.h"
#include "icons.h"

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    F16, F18, F18B, F21X, F22X, F25X, F30X,
    I16, I20, I26, I34, I44,
    F_COUNT
} rk_font_id;

typedef struct {
    uint32_t ground;
    uint32_t ink;
    uint32_t dim;
    uint32_t accent;
    uint32_t wash;
} rk_palette;

extern rk_palette rk_plain;
extern uint32_t rk_surface;
extern uint32_t rk_raised;

#define RK_NO_COLOR UINT32_MAX
#define RK_TAP_TRAVEL 26

extern int rk_travel;

void rk_draw_init(void);
void rk_draw_free(void);
const lv_font_t *rk_font(rk_font_id id);
int rk_tall(rk_font_id id);
lv_color_t rk_rgb(uint32_t c);

lv_obj_t *rk_box(lv_obj_t *parent, int x, int y, int w, int h);
lv_obj_t *rk_filled(lv_obj_t *parent, int x, int y, int w, int h, int radius, uint32_t color);
lv_obj_t *rk_solid(lv_obj_t *o, uint32_t color);
lv_obj_t *rk_words(lv_obj_t *parent, int x, int y, int w, int rows, rk_font_id f, uint32_t color, const char *s);
lv_obj_t *rk_icon(lv_obj_t *parent, const char *symbol, rk_font_id size, uint32_t color);
void rk_set_words(lv_obj_t *label, const char *s);

typedef void (*rk_action)(int);
lv_obj_t *rk_button(lv_obj_t *parent, int x, int y, int w, int h, rk_action run, int arg);
lv_obj_t *rk_icon_button(lv_obj_t *parent, int x, int y, int size, const char *symbol, rk_font_id f, uint32_t color, rk_action run, int arg);
lv_obj_t *rk_text_button(lv_obj_t *parent, int x, int y, int w, int h, uint32_t back, uint32_t ink, const char *s, rk_action run, int arg);

typedef struct {
    lv_obj_t *obj;
    lv_img_dsc_t image;
} rk_picture;

void rk_picture_create(rk_picture *p, lv_obj_t *parent, int x, int y);
void rk_picture_set(rk_picture *p, const uint32_t *data, int size, bool has_alpha);

/* Snowsky Disc battery sysfs reader (-1 if unavailable) */
int rk_battery_percent(bool *charging_out);
lv_obj_t *rk_status_battery(lv_obj_t *parent, int y);

#endif
