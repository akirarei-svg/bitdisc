#include "app.h"

#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define WIFI_MAX_ROWS 32
#define WIFI_TIMEOUT_MS 90000U
#define WIFI_STOP_MS 5000U

typedef struct {
    char address[18];
    char ssid_hex[65];
    char name[128];
    const char *security;
    lv_obj_t *subtitle;
} wifi_entry;

static lv_obj_t *radio_screen;
static lv_obj_t *parent_screen;
static lv_obj_t *toggle_btn;
static lv_obj_t *refresh_btn;
static lv_obj_t *list_box;
static lv_obj_t *spinner;
static lv_obj_t *status_lbl;

static lv_obj_t *pw_screen;
static lv_obj_t *pw_title;
static lv_obj_t *pw_field;
static lv_obj_t *pw_status;
static lv_obj_t *pw_keyboard;
static lv_obj_t *pw_reveal;
static lv_obj_t *pw_submit;
static lv_obj_t *pw_forget;

static wifi_entry entries[WIFI_MAX_ROWS];
static size_t entry_count;
static wifi_entry *editing_entry;
static bool editing_has_saved;

static char connected_bssid[18];
static bool busy;
static bool stopping;
static bool timed_out;
static bool need_scan_after_done;
static pid_t child_pid;
static int channel = -1;
static uint32_t op_started_ms;
static char rx_line[768];
static size_t rx_len;
static bool rx_overflow;
static char wifi_tx_buf[512];
static size_t wifi_tx_len;

static const char *kb_lower[] = {
    "q", "w", "e", "r", "t", "y", "u", "i", "o", "p", "\n",
    " ", "a", "s", "d", "f", "g", "h", "j", "k", "l", " ", "\n",
    " ", "ABC", "z", "x", "c", "v", "b", "n", "m", LV_SYMBOL_BACKSPACE, " ", "\n",
    " ", "1#", "-", "_", " ", ".", " ", ""
};

static const char *kb_upper[] = {
    "Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P", "\n",
    " ", "A", "S", "D", "F", "G", "H", "J", "K", "L", " ", "\n",
    " ", "abc", "Z", "X", "C", "V", "B", "N", "M", LV_SYMBOL_BACKSPACE, " ", "\n",
    " ", "1#", "-", "_", " ", ".", " ", ""
};

#define MODE_KEY (LV_BTNMATRIX_CTRL_CLICK_TRIG | LV_BTNMATRIX_CTRL_NO_REPEAT | 4)
#define KEY_GAP(w) (LV_BTNMATRIX_CTRL_HIDDEN | (w))

static const lv_btnmatrix_ctrl_t kb_letter_ctrl[] = {
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    KEY_GAP(1), 2, 2, 2, 2, 2, 2, 2, 2, 2, KEY_GAP(1),
    KEY_GAP(1), MODE_KEY, 2, 2, 2, 2, 2, 2, 2, 3, KEY_GAP(1),
    KEY_GAP(2), MODE_KEY, 2, 2, 8, 2, KEY_GAP(2)
};

static const char *kb_sym[] = {
    "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "\n",
    "!", "@", "#", "$", "%", "^", "&", "*", "(", ")", "+", "=", "\n",
    "~", "`", "[", "]", "{", "}", "/", "\\", "|", "<", ">", "?", "\n",
    " ", "abc", ",", ":", ";", "'", "\"", " ", LV_SYMBOL_BACKSPACE, " ", ""
};

static const lv_btnmatrix_ctrl_t kb_sym_ctrl[] = {
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    KEY_GAP(2), MODE_KEY, 2, 2, 2, 2, 2, 5, 4, KEY_GAP(2)
};

static void set_busy(bool active)
{
    busy = active;
    op_started_ms = app_now_ms();
    if (!toggle_btn || !refresh_btn || !spinner)
        return;
    lv_label_set_text(lv_obj_get_child(toggle_btn, 0), child_pid ? "Wi-Fi Off" : "Wi-Fi On");
    if (active) {
        lv_obj_add_state(refresh_btn, LV_STATE_DISABLED);
        lv_obj_clear_flag(spinner, LV_OBJ_FLAG_HIDDEN);
    } else {
        if (child_pid && !stopping)
            lv_obj_clear_state(refresh_btn, LV_STATE_DISABLED);
        lv_obj_add_flag(spinner, LV_OBJ_FLAG_HIDDEN);
    }
}

static void clear_rows(void)
{
    if (list_box)
        lv_obj_clean(list_box);
    entry_count = 0;
}

static void stop_radio(const char *msg)
{
    if (!child_pid || stopping)
        return;
    kill(-child_pid, SIGTERM);
    stopping = true;
    wifi_tx_len = 0;
    set_busy(true);
    if (toggle_btn)
        lv_obj_add_state(toggle_btn, LV_STATE_DISABLED);
    if (status_lbl)
        lv_label_set_text(status_lbl, msg);
}

static void wifi_flush_tx(void)
{
    while (channel >= 0 && wifi_tx_len > 0) {
        ssize_t n = send(channel, wifi_tx_buf, wifi_tx_len, MSG_NOSIGNAL);
        if (n > 0) {
            if ((size_t)n < wifi_tx_len)
                memmove(wifi_tx_buf, wifi_tx_buf + n, wifi_tx_len - (size_t)n);
            wifi_tx_len -= (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
}

static bool send_wifi_cmd(const char *cmd, const wifi_entry *e, const char *password)
{
    if (channel < 0 || !child_pid || stopping)
        return false;
    if (strcmp(cmd, "scan") != 0 && strcmp(cmd, "forget") != 0 && strcmp(cmd, "auto") != 0) {
        connected_bssid[0] = '\0';
        ui_on_wifi_changed(false);
        for (size_t i = 0; i < entry_count; ++i)
            lv_label_set_text(entries[i].subtitle, entries[i].security);
    }

    char req[192];
    int len = snprintf(req, sizeof(req), "%s\t%s\t%s\t%s\n", cmd,
                       e ? e->address : "", e ? e->ssid_hex : "",
                       password ? password : "");
    if (len < 0 || (size_t)len >= sizeof(req)) {
        memset(req, 0, sizeof(req));
        if (status_lbl)
            lv_label_set_text(status_lbl, "Request too long");
        return false;
    }

    wifi_flush_tx();
    bool ok = false;
    if (wifi_tx_len == 0) {
        size_t off = 0;
        ok = true;
        while (off < (size_t)len) {
            ssize_t sent = send(channel, req + off, (size_t)len - off, MSG_NOSIGNAL);
            if (sent > 0) {
                off += (size_t)sent;
            } else if (sent < 0 && errno == EINTR) {
                continue;
            } else if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                size_t rem = (size_t)len - off;
                if (rem <= sizeof(wifi_tx_buf)) {
                    memcpy(wifi_tx_buf, req + off, rem);
                    wifi_tx_len = rem;
                } else {
                    ok = false;
                }
                break;
            } else {
                ok = false;
                break;
            }
        }
    } else if (wifi_tx_len + (size_t)len <= sizeof(wifi_tx_buf)) {
        memcpy(wifi_tx_buf + wifi_tx_len, req, (size_t)len);
        wifi_tx_len += (size_t)len;
        wifi_flush_tx();
        ok = true;
    }
    memset(req, 0, sizeof(req));
    if (!ok) {
        stop_radio("Wi-Fi service error");
        return false;
    }
    set_busy(true);
    return true;
}

static void do_scan(void)
{
    if (!send_wifi_cmd("scan", NULL, NULL))
        return;
    clear_rows();
    lv_label_set_text(status_lbl, "Scanning...");
}

static bool is_remembered(const wifi_entry *e)
{
    char file[180];
    snprintf(file, sizeof(file), BITDISC_PROFILE_DIR "/wifi-%s", e->ssid_hex);
    return strcmp(e->security, "WPA/WPA2") == 0 && access(file, F_OK) == 0;
}

static void refresh_row_subtitle(wifi_entry *e)
{
    if (strcmp(connected_bssid, e->address) == 0)
        lv_label_set_text(e->subtitle, "Connected / Tap to disconnect");
    else if (is_remembered(e))
        lv_label_set_text(e->subtitle, "Saved / WPA2");
    else
        lv_label_set_text(e->subtitle, e->security);
}

static void set_mask(bool masked)
{
    uint32_t pos = lv_textarea_get_cursor_pos(pw_field);
    lv_textarea_set_password_mode(pw_field, masked);
    lv_textarea_set_cursor_pos(pw_field, (int32_t)pos);
    lv_label_set_text(lv_obj_get_child(pw_reveal, 0), masked ? "Show" : "Hide");
}

static void on_toggle_mask(lv_event_t *e)
{
    (void)e;
    set_mask(!lv_textarea_get_password_mode(pw_field));
}

static void close_pw_editor(void)
{
    lv_textarea_set_text(pw_field, "");
    set_mask(true);
    editing_entry = NULL;
    lv_scr_load(radio_screen);
}

static void set_pw_kb_mode(int mode)
{
    if (!pw_keyboard)
        return;
    if (mode == 1) {
        lv_btnmatrix_set_map(pw_keyboard, kb_upper);
        lv_btnmatrix_set_ctrl_map(pw_keyboard, kb_letter_ctrl);
    } else if (mode == 2) {
        lv_btnmatrix_set_map(pw_keyboard, kb_sym);
        lv_btnmatrix_set_ctrl_map(pw_keyboard, kb_sym_ctrl);
    } else {
        lv_btnmatrix_set_map(pw_keyboard, kb_lower);
        lv_btnmatrix_set_ctrl_map(pw_keyboard, kb_letter_ctrl);
    }
}

static void on_pw_kb_event(lv_event_t *e)
{
    lv_obj_t *kb = lv_event_get_target(e);
    uint16_t btn_id = lv_btnmatrix_get_selected_btn(kb);
    if (btn_id == LV_BTNMATRIX_BTN_NONE)
        return;
    const char *txt = lv_btnmatrix_get_btn_text(kb, btn_id);
    if (!txt || !txt[0])
        return;
    if (strcmp(txt, "ABC") == 0) {
        set_pw_kb_mode(1);
    } else if (strcmp(txt, "abc") == 0) {
        set_pw_kb_mode(0);
    } else if (strcmp(txt, "1#") == 0) {
        set_pw_kb_mode(2);
    } else if (strcmp(txt, LV_SYMBOL_BACKSPACE) == 0) {
        lv_textarea_del_char(pw_field);
    } else {
        lv_textarea_add_text(pw_field, txt);
    }
}

static void open_pw_editor(wifi_entry *e)
{
    editing_entry = e;
    editing_has_saved = is_remembered(e);
    lv_label_set_text(pw_title, e->name);
    lv_textarea_set_text(pw_field, "");
    set_mask(true);
    lv_textarea_set_placeholder_text(pw_field, editing_has_saved ? "Use saved key" : "Wi-Fi password");
    lv_label_set_text(pw_status, editing_has_saved ? "Blank = saved key" : "8-63 chars");
    lv_obj_set_width(pw_submit, editing_has_saved ? 108 : 154);
    lv_obj_align(pw_submit, LV_ALIGN_TOP_MID, editing_has_saved ? 49 : 0, 285);
    if (editing_has_saved)
        lv_obj_clear_flag(pw_forget, LV_OBJ_FLAG_HIDDEN);
    else
        lv_obj_add_flag(pw_forget, LV_OBJ_FLAG_HIDDEN);
    set_pw_kb_mode(0);
    lv_scr_load(pw_screen);
}

static void on_forget(lv_event_t *e)
{
    (void)e;
    if (editing_entry && child_pid && !busy && send_wifi_cmd("forget", editing_entry, NULL))
        close_pw_editor();
}

static void on_pw_event(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_READY) {
        close_pw_editor();
        return;
    }
    const char *val = lv_textarea_get_text(pw_field);
    size_t len = strlen(val);
    size_t printable = 0;
    while (val[printable] >= ' ' && val[printable] <= '~')
        ++printable;
    bool recall = editing_has_saved && len == 0;
    if (!recall && (len < 8 || len > 64 || printable != len ||
        (len == 64 && strspn(val, "0123456789abcdefABCDEF") != len))) {
        lv_label_set_text(pw_status, "Need 8-63 ASCII or 64 hex");
        return;
    }
    if (!editing_entry || !child_pid || busy) {
        lv_label_set_text(pw_status, "Wi-Fi busy, coba lagi");
        return;
    }
    if (send_wifi_cmd(recall ? "recall" : "connect", editing_entry, val)) {
        lv_label_set_text(status_lbl, "Connecting...");
        close_pw_editor();
    } else {
        lv_label_set_text(pw_status, "Gagal kirim ke Wi-Fi");
    }
}

static void on_pw_submit(lv_event_t *e)
{
    (void)e;
    lv_event_send(pw_field, LV_EVENT_READY, NULL);
}

static void on_entry_click(lv_event_t *e)
{
    wifi_entry *entry = lv_event_get_user_data(e);
    if (busy || !child_pid)
        return;
    if (strcmp(connected_bssid, entry->address) == 0) {
        if (send_wifi_cmd("disconnect", entry, NULL))
            lv_label_set_text(status_lbl, "Disconnecting...");
    } else if (strcmp(entry->security, "Open") == 0) {
        if (send_wifi_cmd("connect", entry, NULL))
            lv_label_set_text(status_lbl, "Connecting...");
    } else if (strcmp(entry->security, "WPA/WPA2") == 0) {
        open_pw_editor(entry);
    } else {
        lv_label_set_text(status_lbl, "Unsupported security");
    }
}

static bool valid_bssid(const char *addr)
{
    if (strlen(addr) != 17)
        return false;
    for (size_t i = 0; i < 17; ++i) {
        if ((i % 3) == 2 ? addr[i] != ':' : !isxdigit((unsigned char)addr[i]))
            return false;
    }
    return true;
}

static unsigned char decode_ssid_byte(const char **p)
{
    const char *cur = *p;
    unsigned char v = (unsigned char)*cur++;
    if (v == '\\' && *cur) {
        v = (unsigned char)*cur++;
        if (v == 'x' && isxdigit((unsigned char)cur[0]) && isxdigit((unsigned char)cur[1])) {
            char hex[3] = {cur[0], cur[1], '\0'};
            v = (unsigned char)strtoul(hex, NULL, 16);
            cur += 2;
        } else if (v == 'n') {
            v = '\n';
        } else if (v == 'r') {
            v = '\r';
        } else if (v == 't') {
            v = '\t';
        } else if (v == 'e') {
            v = 0x1b;
        }
    }
    *p = cur;
    return v;
}

static void add_wifi_row(char *record)
{
    char *flags = strchr(record, '\t');
    if (!flags || entry_count >= WIFI_MAX_ROWS)
        return;
    *flags++ = '\0';
    char *name = strchr(flags, '\t');
    if (!name || !valid_bssid(record) || !name[1])
        return;
    *name++ = '\0';

    for (size_t i = 0; i < entry_count; ++i) {
        if (strcmp(entries[i].address, record) == 0)
            return;
    }

    wifi_entry *e = &entries[entry_count++];
    snprintf(e->address, sizeof(e->address), "%s", record);
    e->ssid_hex[0] = '\0';

    size_t len = 0;
    const char *enc = name;
    while (*enc && len < 32) {
        unsigned char b = decode_ssid_byte(&enc);
        snprintf(e->ssid_hex + len * 2, 3, "%02x", (unsigned int)b);
        e->name[len++] = (b < 32 || b == 127) ? '?' : (char)b;
    }
    e->name[len] = '\0';

    if (strstr(flags, "PSK"))
        e->security = "WPA/WPA2";
    else if (strstr(flags, "[ESS]") && !strstr(flags, "WPA") && !strstr(flags, "RSN") && !strstr(flags, "WEP"))
        e->security = "Open";
    else
        e->security = "Unsupported";

    lv_obj_t *row = lv_btn_create(list_box);
    lv_obj_set_size(row, lv_pct(100), 58);
    lv_obj_set_style_bg_color(row, lv_color_hex(0x1F1F1F), 0);
    lv_obj_set_style_radius(row, 12, 0);
    lv_obj_set_style_shadow_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_add_event_cb(row, on_entry_click, LV_EVENT_CLICKED, e);

    lv_obj_t *ico = lv_label_create(row);
    lv_label_set_text(ico, LV_SYMBOL_WIFI);
    lv_obj_set_style_text_color(ico, lv_color_hex(0xE8E8E8), 0);
    lv_obj_align(ico, LV_ALIGN_LEFT_MID, 14, 0);

    lv_obj_t *lbl = lv_label_create(row);
    lv_obj_set_size(lbl, 206, 24);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_20, 0);
    lv_label_set_text(lbl, e->name);
    lv_obj_set_pos(lbl, 40, 5);

    e->subtitle = lv_label_create(row);
    lv_obj_set_style_text_font(e->subtitle, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(e->subtitle, lv_color_hex(0xA8A8A8), 0);
    lv_obj_set_pos(e->subtitle, 40, 32);
    refresh_row_subtitle(e);
}

static void handle_wifi_line(void)
{
    char *payload = strchr(rx_line, '\t');
    if (!payload || stopping)
        return;
    *payload++ = '\0';

    if (strcmp(rx_line, "READY") == 0) {
        if (radio_screen && lv_scr_act() == radio_screen)
            do_scan();
        else
            send_wifi_cmd("auto", NULL, NULL);
    } else if (strcmp(rx_line, "ROW") == 0) {
        if (list_box)
            add_wifi_row(payload);
    } else if (strcmp(rx_line, "LINK") == 0) {
        snprintf(connected_bssid, sizeof(connected_bssid), "%s", payload);
        ui_on_wifi_changed(connected_bssid[0] != '\0');
        for (size_t i = 0; i < entry_count; ++i)
            refresh_row_subtitle(&entries[i]);
    } else if (strcmp(rx_line, "STATUS") == 0) {
        if (!entry_count && strcmp(payload, "Select a network") == 0)
            payload = "No Wi-Fi found";
        if (status_lbl)
            lv_label_set_text(status_lbl, payload);
        ui_set_status(payload);
    } else if (strcmp(rx_line, "DONE") == 0) {
        set_busy(false);
        for (size_t i = 0; i < entry_count; ++i)
            refresh_row_subtitle(&entries[i]);
        if (need_scan_after_done && child_pid && !stopping && radio_screen && lv_scr_act() == radio_screen) {
            need_scan_after_done = false;
            do_scan();
        }
    }
}

static void read_channel(void)
{
    int fd = channel;
    if (fd < 0)
        return;
    char buf[1024];
    ssize_t n;
    while (channel == fd && (n = recv(fd, buf, sizeof(buf), 0)) > 0) {
        for (ssize_t i = 0; i < n; ++i) {
            if (channel != fd)
                return;
            if (buf[i] == '\n') {
                rx_line[rx_len] = '\0';
                if (!rx_overflow)
                    handle_wifi_line();
                rx_len = 0;
                rx_overflow = false;
            } else if (rx_len < sizeof(rx_line) - 1) {
                rx_line[rx_len++] = buf[i];
            } else {
                rx_overflow = true;
            }
        }
    }
}

static bool launch_radio(void)
{
    child_pid = start_child("wifi.sh", NULL, &channel);
    if (child_pid <= 0) {
        child_pid = 0;
        return false;
    }
    stopping = false;
    timed_out = false;
    rx_len = 0;
    rx_overflow = false;
    wifi_tx_len = 0;
    return true;
}

static void enable_radio(void)
{
    if (launch_radio()) {
        lv_obj_add_state(toggle_btn, LV_STATE_CHECKED);
        lv_label_set_text(status_lbl, "Starting Wi-Fi...");
        set_busy(true);
    } else {
        lv_obj_clear_state(toggle_btn, LV_STATE_CHECKED);
        lv_label_set_text(status_lbl, "Cannot start Wi-Fi");
    }
}

static void on_toggle(lv_event_t *e)
{
    (void)e;
    if (lv_obj_has_state(toggle_btn, LV_STATE_CHECKED)) {
        if (!child_pid)
            enable_radio();
    } else {
        stop_radio("Turning off...");
    }
}

static void on_refresh(lv_event_t *e)
{
    (void)e;
    if (child_pid && !busy)
        do_scan();
}

static void on_back(lv_event_t *e)
{
    (void)e;
    if (parent_screen)
        lv_scr_load(parent_screen);
}

static void on_wifi_gesture(lv_event_t *e)
{
    (void)e;
    lv_indev_t *indev = lv_indev_get_act();
    if (indev && lv_indev_get_gesture_dir(indev) == LV_DIR_RIGHT && parent_screen)
        lv_scr_load(parent_screen);
}

static lv_obj_t *make_btn(lv_obj_t *parent, const char *txt, lv_coord_t x, lv_coord_t y,
                          lv_event_cb_t cb, lv_event_code_t code)
{
    lv_obj_t *btn = lv_btn_create(parent);
    lv_obj_set_size(btn, 42, 40);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x1F1F1F), 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, txt);
    lv_obj_center(lbl);
    lv_obj_add_event_cb(btn, cb, code, NULL);
    return btn;
}

static lv_obj_t *make_screen(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x000000), 0);
    lv_obj_set_style_text_color(scr, lv_color_white(), 0);
    return scr;
}

static lv_obj_t *make_header_row(lv_obj_t *parent, lv_coord_t y)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_remove_style_all(row);
    lv_obj_set_pos(row, 0, y);
    lv_obj_set_size(row, 360, 42);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 4, 0);
    return row;
}

static lv_obj_t *make_flat_icon_btn(lv_obj_t *parent, const char *txt, lv_event_cb_t cb)
{
    lv_obj_t *btn = make_btn(parent, txt, 0, 0, cb, LV_EVENT_CLICKED);
    lv_obj_set_size(btn, 38, 38);
    lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_opa(btn, 40, LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(btn, lv_color_white(), LV_STATE_PRESSED);
    return btn;
}

static void build_wifi_screens(void)
{
    radio_screen = make_screen();
    lv_obj_clear_flag(radio_screen, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(radio_screen, on_wifi_gesture, LV_EVENT_GESTURE, NULL);

    lv_obj_t *hdr = make_header_row(radio_screen, 24);
    make_flat_icon_btn(hdr, LV_SYMBOL_LEFT, on_back);
    lv_obj_t *title = lv_label_create(hdr);
    lv_label_set_text(title, "Wi-Fi");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);
    refresh_btn = make_flat_icon_btn(hdr, LV_SYMBOL_REFRESH, on_refresh);
    lv_obj_add_state(refresh_btn, LV_STATE_DISABLED);

    status_lbl = lv_label_create(radio_screen);
    lv_obj_set_width(status_lbl, 230);
    lv_obj_set_style_text_align(status_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(status_lbl, lv_color_hex(0xA8A8A8), 0);
    lv_obj_align(status_lbl, LV_ALIGN_TOP_MID, 0, 74);

    spinner = lv_spinner_create(radio_screen, 900, 80);
    lv_obj_set_size(spinner, 22, 22);
    lv_obj_set_pos(spinner, 270, 72);
    lv_obj_set_style_arc_color(spinner, lv_color_hex(0xE8E8E8), LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(spinner, 3, LV_PART_MAIN);
    lv_obj_set_style_arc_width(spinner, 3, LV_PART_INDICATOR);
    lv_obj_add_flag(spinner, LV_OBJ_FLAG_HIDDEN);

    list_box = lv_obj_create(radio_screen);
    lv_obj_remove_style_all(list_box);
    lv_obj_set_size(list_box, 270, 174);
    lv_obj_set_pos(list_box, 45, 100);
    lv_obj_set_flex_flow(list_box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(list_box, 5, 0);
    lv_obj_set_scroll_dir(list_box, LV_DIR_VER);

    toggle_btn = make_btn(radio_screen, "Wi-Fi On", 106, 286, on_toggle, LV_EVENT_VALUE_CHANGED);
    lv_obj_set_size(toggle_btn, 148, 40);
    lv_obj_add_flag(toggle_btn, LV_OBJ_FLAG_CHECKABLE);
    lv_obj_set_style_bg_color(toggle_btn, lv_color_hex(0xE8E8E8), LV_STATE_CHECKED);
    lv_obj_set_style_text_color(toggle_btn, lv_color_hex(0x111111), LV_STATE_CHECKED);

    pw_screen = make_screen();
    lv_obj_t *pw_hdr = make_header_row(pw_screen, 18);
    make_flat_icon_btn(pw_hdr, LV_SYMBOL_LEFT, on_pw_event);
    pw_title = lv_label_create(pw_hdr);
    lv_obj_set_width(pw_title, LV_SIZE_CONTENT);
    lv_obj_set_style_max_width(pw_title, 180, 0);
    lv_obj_set_style_text_font(pw_title, &lv_font_montserrat_20, 0);
    lv_label_set_long_mode(pw_title, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(pw_title, LV_TEXT_ALIGN_LEFT, 0);

    pw_field = lv_textarea_create(pw_screen);
    lv_obj_set_style_bg_color(pw_field, lv_color_hex(0x1F1F1F), 0);
    lv_obj_set_style_border_color(pw_field, lv_color_hex(0xE8E8E8), 0);
    lv_obj_set_style_text_color(pw_field, lv_color_white(), 0);
    lv_obj_set_size(pw_field, 190, 40);
    lv_obj_align(pw_field, LV_ALIGN_TOP_MID, -34, 64);
    lv_textarea_set_one_line(pw_field, true);
    lv_textarea_set_password_mode(pw_field, true);
    lv_textarea_set_password_show_time(pw_field, 0);
    lv_textarea_set_max_length(pw_field, 64);

    pw_reveal = make_btn(pw_screen, "Show", 248, 64, on_toggle_mask, LV_EVENT_CLICKED);
    lv_obj_set_size(pw_reveal, 62, 40);

    pw_status = lv_label_create(pw_screen);
    lv_label_set_text(pw_status, "");
    lv_obj_set_width(pw_status, 280);
    lv_obj_set_style_text_font(pw_status, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_align(pw_status, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(pw_status, lv_color_hex(0xA8A8A8), 0);
    lv_obj_align(pw_status, LV_ALIGN_TOP_MID, 0, 108);

    pw_keyboard = lv_btnmatrix_create(pw_screen);
    lv_obj_remove_style_all(pw_keyboard);
    lv_obj_clear_flag(pw_keyboard, LV_OBJ_FLAG_CLICK_FOCUSABLE);
    lv_obj_set_style_base_dir(pw_keyboard, LV_BASE_DIR_LTR, 0);
    lv_obj_set_size(pw_keyboard, 316, 152);
    lv_obj_align(pw_keyboard, LV_ALIGN_TOP_MID, 0, 126);
    lv_obj_set_style_pad_gap(pw_keyboard, 3, LV_PART_MAIN);
    lv_obj_set_style_text_font(pw_keyboard, &lv_font_montserrat_20, LV_PART_ITEMS);
    lv_obj_set_style_text_color(pw_keyboard, lv_color_white(), LV_PART_ITEMS);
    lv_obj_set_style_radius(pw_keyboard, 10, LV_PART_ITEMS);
    lv_obj_set_style_bg_color(pw_keyboard, lv_color_white(), LV_PART_ITEMS);
    lv_obj_set_style_bg_opa(pw_keyboard, 26, LV_PART_ITEMS);
    lv_obj_set_style_bg_color(pw_keyboard, lv_color_hex(0xE8E8E8), LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_text_color(pw_keyboard, lv_color_black(), LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(pw_keyboard, LV_OPA_COVER, LV_PART_ITEMS | LV_STATE_PRESSED);
    set_pw_kb_mode(0);
    lv_obj_add_event_cb(pw_keyboard, on_pw_kb_event, LV_EVENT_VALUE_CHANGED, NULL);

    pw_forget = make_btn(pw_screen, "Forget", 77, 285, on_forget, LV_EVENT_CLICKED);
    lv_obj_set_size(pw_forget, 92, 40);
    pw_submit = make_btn(pw_screen, "Connect", 0, 0, on_pw_submit, LV_EVENT_CLICKED);
    lv_obj_set_size(pw_submit, 154, 40);
    lv_obj_set_style_bg_color(pw_submit, lv_color_hex(0xE8E8E8), 0);
    lv_obj_set_style_text_color(pw_submit, lv_color_hex(0x111111), 0);
    lv_obj_add_event_cb(pw_field, on_pw_event, LV_EVENT_READY, NULL);
}

void wifi_poll(void)
{
    if (!child_pid)
        return;
    wifi_flush_tx();
    read_channel();
    uint32_t elapsed = app_now_ms() - op_started_ms;
    if (stopping && elapsed >= WIFI_STOP_MS) {
        kill(-child_pid, SIGKILL);
    } else if (!stopping && busy && elapsed >= WIFI_TIMEOUT_MS) {
        timed_out = true;
        stop_radio("Wi-Fi timed out");
    }

    pid_t done = waitpid(child_pid, NULL, WNOHANG);
    if (!done || (done < 0 && errno == EINTR))
        return;

    read_channel();
    if (channel >= 0) {
        close(channel);
        channel = -1;
    }
    child_pid = 0;
    wifi_tx_len = 0;
    if (editing_entry && lv_scr_act() == pw_screen)
        close_pw_editor();
    connected_bssid[0] = '\0';
    ui_on_wifi_changed(false);
    clear_rows();
    set_busy(false);
    if (toggle_btn)
        lv_obj_clear_state(toggle_btn, LV_STATE_CHECKED | LV_STATE_DISABLED);
    if (refresh_btn)
        lv_obj_add_state(refresh_btn, LV_STATE_DISABLED);
    if (stopping && !timed_out && status_lbl)
        lv_label_set_text(status_lbl, "Off");
}

bool wifi_is_connected(void)
{
    return child_pid > 0 && !stopping && connected_bssid[0] != '\0';
}

void wifi_auto_start(void)
{
    if (child_pid)
        return;
    if (launch_radio()) {
        set_busy(true);
        ui_set_status("Connecting saved Wi-Fi...");
    }
}

void wifi_open(lv_obj_t *parent)
{
    if (!radio_screen)
        build_wifi_screens();
    parent_screen = parent;
    if (child_pid) {
        lv_obj_add_state(toggle_btn, LV_STATE_CHECKED);
        if (!busy && !stopping)
            lv_obj_clear_state(refresh_btn, LV_STATE_DISABLED);
    }
    lv_scr_load(radio_screen);
    if (!child_pid) {
        need_scan_after_done = false;
        enable_radio();
    } else if (!busy) {
        need_scan_after_done = false;
        do_scan();
    } else {
        /* Auto-connect or previous op still running: show status and auto-scan right when it finishes */
        need_scan_after_done = (entry_count == 0);
        if (status_lbl && (!connected_bssid[0]))
            lv_label_set_text(status_lbl, "Connecting saved Wi-Fi...");
    }
}

void wifi_close(void)
{
    stop_radio("Turning off...");
    while (child_pid) {
        wifi_poll();
        usleep(10000);
    }
}
