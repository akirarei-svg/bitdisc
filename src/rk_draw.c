#include "rk_draw.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern const char rk_font_medium[], rk_font_medium_end[];
extern const char rk_font_bold[], rk_font_bold_end[];
extern const char rk_font_black[], rk_font_black_end[];
extern const char rk_font_icons[], rk_font_icons_end[];

/* Rimakata signature warm dark coral palette */
rk_palette rk_plain = {
    .ground = 0x000000,
    .ink    = 0xFFFFFF,
    .dim    = 0xA8A8A8,
    .accent = 0xE8E8E8,
    .wash   = 0x1E1E1E,
};
uint32_t rk_surface = 0x1F1F1F;
uint32_t rk_raised  = 0x333333;
int rk_travel;

static lv_font_t *fonts[F_COUNT];
static lv_font_t *cjk_fonts[I16];

static const struct {
    const char *name;
    const char *from;
    const char *to;
    int size;
} font_specs[F_COUNT] = {
    [F16]  = {"rk-m", rk_font_medium, rk_font_medium_end, 16},
    [F18]  = {"rk-m", rk_font_medium, rk_font_medium_end, 18},
    [F18B] = {"rk-b", rk_font_bold,   rk_font_bold_end,   18},
    [F21X] = {"rk-x", rk_font_black,  rk_font_black_end,  21},
    [F22X] = {"rk-x", rk_font_black,  rk_font_black_end,  22},
    [F25X] = {"rk-x", rk_font_black,  rk_font_black_end,  25},
    [F30X] = {"rk-x", rk_font_black,  rk_font_black_end,  30},
    [I16]  = {"rk-i", rk_font_icons,  rk_font_icons_end,  16},
    [I20]  = {"rk-i", rk_font_icons,  rk_font_icons_end,  20},
    [I26]  = {"rk-i", rk_font_icons,  rk_font_icons_end,  26},
    [I34]  = {"rk-i", rk_font_icons,  rk_font_icons_end,  34},
    [I44]  = {"rk-i", rk_font_icons,  rk_font_icons_end,  44},
};

void rk_draw_init(void)
{
    const char *cjk_path = "/usr/project/config/fonts/SourceHanSans-Regular.ttc";
    bool has_cjk = (access(cjk_path, R_OK) == 0);

    for (int i = 0; i < F_COUNT; ++i) {
        lv_ft_info_t info;
        memset(&info, 0, sizeof(info));
        info.name = font_specs[i].name;
        info.mem = font_specs[i].from;
        info.mem_size = (size_t)(font_specs[i].to - font_specs[i].from);
        info.weight = (uint16_t)font_specs[i].size;
        if (lv_ft_font_init(&info)) {
            fonts[i] = info.font;
            fonts[i]->fallback = &lv_font_montserrat_20;
        }
        if (has_cjk && i < I16 && fonts[i]) {
            lv_ft_info_t cf;
            memset(&cf, 0, sizeof(cf));
            cf.name = cjk_path;
            cf.weight = (uint16_t)font_specs[i].size;
            if (lv_ft_font_init(&cf)) {
                cjk_fonts[i] = cf.font;
                cjk_fonts[i]->fallback = &lv_font_montserrat_20;
                fonts[i]->fallback = cjk_fonts[i];
            }
        }
    }
}

void rk_draw_free(void)
{
    for (int i = 0; i < F_COUNT; ++i) {
        if (fonts[i]) {
            lv_ft_font_destroy(fonts[i]);
            fonts[i] = NULL;
        }
    }
    for (int i = 0; i < I16; ++i) {
        if (cjk_fonts[i]) {
            lv_ft_font_destroy(cjk_fonts[i]);
            cjk_fonts[i] = NULL;
        }
    }
}

const lv_font_t *rk_font(rk_font_id id)
{
    if (id < F_COUNT && fonts[id])
        return fonts[id];
    return id >= F25X ? &lv_font_montserrat_24 : &lv_font_montserrat_14;
}

int rk_tall(rk_font_id id)
{
    return lv_font_get_line_height(rk_font(id));
}

lv_color_t rk_rgb(uint32_t c)
{
    return lv_color_hex(c);
}

lv_obj_t *rk_box(lv_obj_t *parent, int x, int y, int w, int h)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, (lv_coord_t)x, (lv_coord_t)y);
    lv_obj_set_size(o, (lv_coord_t)w, (lv_coord_t)h);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    return o;
}

lv_obj_t *rk_solid(lv_obj_t *o, uint32_t color)
{
    lv_obj_set_style_bg_color(o, rk_rgb(color), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    return o;
}

lv_obj_t *rk_filled(lv_obj_t *parent, int x, int y, int w, int h, int radius, uint32_t color)
{
    lv_obj_t *o = rk_solid(rk_box(parent, x, y, w, h), color);
    if (radius > 0)
        lv_obj_set_style_radius(o, (lv_coord_t)radius, 0);
    return o;
}

lv_obj_t *rk_words(lv_obj_t *parent, int x, int y, int w, int rows, rk_font_id f, uint32_t color, const char *s)
{
    const lv_font_t *fn = rk_font(f);
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_pos(l, (lv_coord_t)x, (lv_coord_t)y);
    lv_obj_set_width(l, (lv_coord_t)w);
    lv_obj_set_style_text_font(l, fn, 0);
    lv_obj_set_style_text_color(l, rk_rgb(color), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(l, rows > 0 ? LV_LABEL_LONG_DOT : LV_LABEL_LONG_WRAP);
    lv_label_set_text(l, s ? s : "");
    if (rows > 0) {
        int line = lv_font_get_line_height(fn);
        lv_point_t sz;
        lv_txt_get_size(&sz, s ? s : "", fn, 0, 0, (lv_coord_t)w, LV_TEXT_FLAG_NONE);
        int h = sz.y < line ? line : (sz.y > rows * line ? rows * line : sz.y);
        lv_obj_set_height(l, (lv_coord_t)h);
    }
    return l;
}

lv_obj_t *rk_icon(lv_obj_t *parent, const char *symbol, rk_font_id size, uint32_t color)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, rk_font(size), 0);
    lv_obj_set_style_text_color(l, rk_rgb(color), 0);
    lv_label_set_text(l, symbol ? symbol : "");
    lv_obj_center(l);
    return l;
}

void rk_set_words(lv_obj_t *label, const char *s)
{
    if (!label || !s)
        return;
    if (strcmp(lv_label_get_text(label), s) != 0)
        lv_label_set_text(label, s);
}

static void on_rk_button(lv_event_t *e)
{
    lv_obj_t *o = lv_event_get_target(e);
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        lv_obj_set_style_opa(o, LV_OPA_60, 0);
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        lv_obj_set_style_opa(o, LV_OPA_COVER, 0);
    } else if (code == LV_EVENT_CLICKED && rk_travel <= RK_TAP_TRAVEL) {
        rk_action fn = (rk_action)(uintptr_t)lv_event_get_user_data(e);
        if (fn)
            fn((int)(intptr_t)lv_obj_get_user_data(o));
    }
}

lv_obj_t *rk_button(lv_obj_t *parent, int x, int y, int w, int h, rk_action run, int arg)
{
    lv_obj_t *o = rk_box(parent, x, y, w, h);
    lv_obj_set_style_radius(o, (lv_coord_t)(h / 2), 0);
    lv_obj_add_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_user_data(o, (void *)(intptr_t)arg);
    lv_obj_add_event_cb(o, on_rk_button, LV_EVENT_ALL, (void *)(uintptr_t)run);
    return o;
}

#define RK_FINGER 56

static void on_feel_hittest(lv_event_t *e)
{
    lv_obj_t *o = lv_event_get_target(e);
    lv_obj_t *parent = lv_obj_get_parent(o);
    lv_hit_test_info_t *hit = lv_event_get_param(e);
    if (_lv_area_is_point_on(&o->coords, hit->point, 0))
        return;
    for (uint32_t i = 0; i < lv_obj_get_child_cnt(parent); ++i) {
        lv_obj_t *other = lv_obj_get_child(parent, (int32_t)i);
        bool clickable = lv_obj_has_flag(other, LV_OBJ_FLAG_CLICKABLE) &&
                         !lv_obj_has_flag(other, LV_OBJ_FLAG_HIDDEN);
        if (other != o && clickable &&
            (lv_obj_get_height(other) < 100 || lv_obj_check_type(other, &lv_btnmatrix_class)) &&
            _lv_area_is_point_on(&other->coords, hit->point, 0)) {
            hit->res = false;
            return;
        }
    }
}

static void expand_hit(lv_obj_t *o, int size)
{
    if (size >= RK_FINGER)
        return;
    lv_obj_set_ext_click_area(o, (lv_coord_t)((RK_FINGER - size + 1) / 2));
    lv_obj_add_flag(o, LV_OBJ_FLAG_ADV_HITTEST);
    lv_obj_add_event_cb(o, on_feel_hittest, LV_EVENT_HIT_TEST, NULL);
}

lv_obj_t *rk_icon_button(lv_obj_t *parent, int x, int y, int size, const char *symbol, rk_font_id f, uint32_t color, rk_action run, int arg)
{
    lv_obj_t *o = rk_button(parent, x, y, size, size, run, arg);
    expand_hit(o, size);
    rk_icon(o, symbol, f, color);
    return o;
}

lv_obj_t *rk_text_button(lv_obj_t *parent, int x, int y, int w, int h, uint32_t back, uint32_t ink, const char *s, rk_action run, int arg)
{
    lv_obj_t *o = rk_button(parent, x, y, w, h, run, arg);
    expand_hit(o, h);
    if (back != RK_NO_COLOR)
        rk_solid(o, back);
    lv_obj_t *lbl = rk_words(o, 0, 0, w - 12, 1, F18B, ink, s);
    lv_obj_center(lbl);
    return o;
}

void rk_picture_create(rk_picture *p, lv_obj_t *parent, int x, int y)
{
    if (p->obj)
        lv_img_cache_invalidate_src(&p->image);
    memset(p, 0, sizeof(*p));
    p->obj = lv_img_create(parent);
    lv_obj_set_pos(p->obj, (lv_coord_t)x, (lv_coord_t)y);
    lv_obj_add_flag(p->obj, LV_OBJ_FLAG_HIDDEN);
}

void rk_picture_set(rk_picture *p, const uint32_t *data, int size, bool has_alpha)
{
    if (!p || !p->obj)
        return;
    lv_img_cache_invalidate_src(&p->image);
    memset(&p->image, 0, sizeof(p->image));
    p->image.header.cf = has_alpha ? LV_IMG_CF_TRUE_COLOR_ALPHA : LV_IMG_CF_TRUE_COLOR;
    p->image.header.w = (uint32_t)size & 0x7FFU;
    p->image.header.h = (uint32_t)size & 0x7FFU;
    p->image.data_size = (uint32_t)(size * size * 4);
    p->image.data = (const uint8_t *)data;
    if (data) {
        lv_img_set_src(p->obj, &p->image);
        lv_obj_clear_flag(p->obj, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(p->obj, LV_OBJ_FLAG_HIDDEN);
    }
}

int rk_battery_percent(bool *charging_out)
{
    if (charging_out)
        *charging_out = false;
    FILE *f = fopen("/sys/class/power_supply/cw221X-bat/capacity", "r");
    if (!f)
        return -1;
    int pct = -1;
    if (fscanf(f, "%d", &pct) != 1)
        pct = -1;
    fclose(f);
    if (charging_out) {
        FILE *sf = fopen("/sys/class/power_supply/cw221X-bat/status", "r");
        if (sf) {
            char st[32] = {0};
            if (fgets(st, sizeof(st), sf))
                *charging_out = (strncmp(st, "Charging", 8) == 0);
            fclose(sf);
        }
    }
    if (pct < 0)
        return -1;
    if (pct > 100)
        pct = 100;
    return pct;
}

lv_obj_t *rk_status_battery(lv_obj_t *parent, int y)
{
    bool charging = false;
    int pct = rk_battery_percent(&charging);
    char buf[24];
    if (pct < 0)
        return NULL;
    snprintf(buf, sizeof(buf), "%s%d%%", charging ? "+ " : "", pct);
    lv_obj_t *row = rk_box(parent, 120, y, 120, 20);
    lv_obj_t *ico = lv_label_create(row);
    lv_obj_set_style_text_font(ico, rk_font(I16), 0);
    lv_obj_set_style_text_color(ico, rk_rgb(pct <= 15 ? 0xFF5A5F : 0xFFFFFF), 0);
    lv_label_set_text(ico, charging ? IC_BOLT : IC_BATTERY_STD);
    lv_obj_align(ico, LV_ALIGN_CENTER, -24, 0);

    lv_obj_t *lbl = lv_label_create(row);
    lv_obj_set_style_text_font(lbl, rk_font(F16), 0);
    lv_obj_set_style_text_color(lbl, rk_rgb(0xFFFFFF), 0);
    lv_label_set_text(lbl, buf);
    lv_obj_align(lbl, LV_ALIGN_CENTER, 12, 0);
    return row;
}
