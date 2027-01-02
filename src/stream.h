#ifndef RK_STREAM_H
#define RK_STREAM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cover.h"
#include "lrc.h"

#define STREAM_MAX_TRACKS 600
#define STREAM_MAX_ITEMS  128
#define STREAM_MAX_LYRICS 180

typedef struct {
    char id[32];
    char title[128];
    char artist[96];
    char path[256];
    char thumb_url[256];
    int duration_sec;
    bool cached;
    bool liked;
} stream_track;

typedef struct {
    char browse_id[192];
    char title[128];
    char subtitle[128];
    char thumb_url[256];
} stream_item;

/* Lifecycle */
bool stream_start(const char *app_dir, void (*changed)(void));
void stream_signal_stop(void);
void stream_stop(void);
void stream_poll(void);
int stream_fd(void);
bool stream_busy(void);

/* Commands */
bool stream_cookie_check(void);
bool stream_browse(const char *kind, const char *browse_id);
bool stream_search(const char *query);
bool stream_fetch(const char *video_id, uint32_t gen);
bool stream_prefetch(const char *video_id);
bool stream_cover(const char *video_id);
uint64_t stream_thumb_id(const char *key, const char *video_id, const char *thumb_url);
const uint32_t *stream_thumb_lookup(uint64_t id);
void stream_thumb_clear(void);
bool stream_lyrics(const char *artist, const char *title, int duration_sec, const char *track_id);
bool stream_like(const char *video_id, bool liked);
bool stream_add_to_playlist(const char *playlist_id, const char *video_id);
bool stream_track_meta(const char *video_id);

/* Account & status */
bool stream_yt_ok(void);
const char *stream_yt_detail(void);
bool stream_sp_ok(void);
const char *stream_sp_detail(void);
const char *stream_status(void);

/* Browse results */
const char *stream_browse_kind(void);
bool stream_browse_loading(void);
const char *stream_browse_error(void);
int stream_item_count(void);
const stream_item *stream_item_at(int i);
int stream_track_count(void);
const stream_track *stream_track_at(int i);

/* Search results */
const char *stream_search_query(void);
const char *stream_search_artist_name(void);
const char *stream_search_artist_thumb(void);
const char *stream_search_artist_bid(void);
bool stream_search_loading(void);
const char *stream_search_error(void);
int stream_search_count(void);
const stream_track *stream_search_at(int i);

/* Playback events polled by ui_step() */
bool stream_take_play_ready(stream_track *out, uint32_t *gen_out);
bool stream_take_play_error(char *buf, size_t size);
bool stream_take_like_notice(char *buf, size_t size);
bool stream_take_pl_notice(char *buf, size_t size);
const char *stream_meta_id(void);
const char *stream_meta_album_name(void);
const char *stream_meta_album_bid(void);
const char *stream_meta_artist_name(void);
const char *stream_meta_artist_bid(void);
lrc *stream_take_lrc(const char *track_id, bool *done_out);
bool stream_cover_dirty(void);
const cover *stream_get_cover(const char *track_id);

/* Queue */
void stream_queue_set_from_browse(int start, bool shuffle);
void stream_queue_set_from_search(int start, bool shuffle);
void stream_queue_set_tracks(const stream_track *src, int cnt, int start, bool shuffle);
bool stream_queue_play_next(const stream_track *t);
bool stream_queue_add_tail(const stream_track *t);
void stream_queue_clear(void);
void stream_queue_set_shuffle(bool on);
bool stream_queue_shuffle(void);
void stream_queue_set_repeat(int mode); /* 0 off, 1 all, 2 one */
int stream_queue_repeat(void);
int stream_queue_count(void);
int stream_queue_at(void);
bool stream_queue_jump(int pos);
const stream_track *stream_queue_current(void);
const stream_track *stream_queue_track(int pos);
int stream_queue_step(int by, bool ended);
const stream_track *stream_queue_next(void);
void stream_queue_update_liked(const char *id, bool liked);

/* Dirty UI notification flag (set when browse/search/status/cover/lyrics changed) */
bool stream_take_ui_dirty(void);

#endif
