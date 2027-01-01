#ifndef BITDISC_APP_H
#define BITDISC_APP_H

#include "disc_hw.h"
#include "lvgl/lvgl.h"

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

#ifndef BITDISC_VERSION
#define BITDISC_VERSION "0.2.0"
#endif

#define BITDISC_MAX_TRACKS 256
#define BITDISC_MAX_ITEMS  128
#define BITDISC_MAX_LYRICS 160
#define BITDISC_PROFILE_DIR "/tmp/sdcard/bitdisc_profile"

typedef struct {
    char id[32];
    char title[128];
    char artist[96];
    char path[256];
    char thumb_url[256];
    int duration_sec;
    bool cached;
    bool liked;
} bitdisc_track;

typedef struct {
    char browse_id[192];
    char title[128];
    char subtitle[128];
    char thumb_url[256];
    char sample_id[32];
} bitdisc_item;

typedef struct {
    uint32_t time_ms;
    char text[128];
} bitdisc_lyric;

typedef enum {
    PLAYER_IDLE = 0,
    PLAYER_LOADING,
    PLAYER_PLAYING,
    PLAYER_PAUSED,
    PLAYER_FINISHED,
    PLAYER_ERROR,
} player_state_t;

/* main.c */
void app_request_exit(void);
uint32_t app_now_ms(void);

/* process.c */
pid_t start_child(const char *name, const char *arg, int *fd);

/* screen_control.c */
void screen_control_init(void);
bool screen_control_is_off(void);
void screen_control_wake(void);
void screen_control_toggle(void);

/* player.c */
bool player_init(disc_hw_audio *hw, unsigned int initial_volume);
void player_shutdown(void);
int player_play_file(const char *path, int fallback_duration_sec);
void player_toggle_pause(void);
void player_seek_ms(uint32_t target_ms);
bool player_is_seeking(void);
void player_stop(void);
int player_set_volume(unsigned int volume_percent);
unsigned int player_get_volume(void);
player_state_t player_get_state(uint32_t *elapsed_ms, uint32_t *duration_ms, int *sample_rate);
const char *player_get_last_error(void);

/* backend.c */
bool backend_start(void);
void backend_stop(void);
void backend_poll(void);
bool backend_cookie_check(void);
bool backend_set_source(const char *source);
bool backend_browse(const char *kind, const char *browse_id);
bool backend_like(const char *video_id, bool liked);
bool backend_search(const char *query);
bool backend_fetch(const char *video_id, uint32_t gen);
bool backend_prefetch(const char *video_id);
bool backend_cover(const char *video_id);
bool backend_thumb(const char *key, const char *video_id, const char *thumb_url, bool need_mid);
bool backend_lyrics(const char *artist, const char *title, int duration_sec, const char *track_id);
bool backend_sd_scan(void);
bool backend_sd_browse(const char *kind, const char *key);
bool backend_refresh_cache(void);
bool backend_run_diag(void);

/* wifi.c */
void wifi_auto_start(void);
void wifi_open(lv_obj_t *parent);
void wifi_poll(void);
void wifi_close(void);
bool wifi_is_connected(void);

/* ui.c */
void ui_create(void);
void ui_poll(uint32_t now_ms);
void ui_set_status(const char *text);
void ui_show_volume(unsigned int volume_percent);
void ui_on_wifi_changed(bool connected);
void ui_on_cookie_status(bool valid, const char *detail);
void ui_on_spotify_status(bool valid, const char *detail);
void ui_on_source_changed(const char *source);
void ui_on_browse_clear(const char *kind, const char *browse_id);
void ui_on_browse_track(const bitdisc_track *track);
void ui_on_browse_item(const bitdisc_item *item);
void ui_on_browse_done(const char *kind, int count);
void ui_on_browse_error(const char *kind, const char *message);
void ui_on_liked(const char *id, bool liked);
void ui_on_like_error(const char *id, const char *message);
void ui_on_search_clear(void);
void ui_on_search_track(const bitdisc_track *track);
void ui_on_search_done(int count);
void ui_on_search_error(const char *message);
void ui_on_cache_clear(void);
void ui_on_cache_item(const bitdisc_track *track);
void ui_on_cache_done(int count);
void ui_on_sd_stats(int songs, int folders, int artists, int albums, int playlists);
void ui_on_sd_clear(const char *kind);
void ui_on_sd_item(const bitdisc_item *item);
void ui_on_sd_track(const bitdisc_track *track);
void ui_on_sd_list_done(const char *kind, int count);
void ui_on_play_ready(const bitdisc_track *track, uint32_t gen);
void ui_on_download_done(const char *id, const char *path);
void ui_on_play_error(const char *message);
void ui_on_lyric_clear(const char *track_id);
void ui_on_lyric_line(uint32_t time_ms, const char *text, const char *track_id);
void ui_on_lyric_done(int count, bool synced, const char *track_id);
void ui_on_cover_ready(const char *id, const char *full_path, const char *dot_path,
                       uint32_t wash_hex, uint32_t accent_hex);
void ui_on_thumb_ready(const char *key, const char *thumb_path, const char *mid_path, uint32_t wash_hex);
void ui_on_diag_info(const char *ip, const char *dns, const char *proxy_st,
                     const char *ytm_st, const char *cache_st, const char *last_err);
void ui_on_touch_feedback(uint8_t event, lv_coord_t x, lv_coord_t y);
void ui_next_track(void);
void ui_prev_track(void);
void ui_toggle_play_pause(void);

#endif
