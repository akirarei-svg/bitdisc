#include "app.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static pid_t helper_pid;
static int helper_fd = -1;
static char line_buf[4096];
static size_t line_len;
static bool line_overflow;
static char tx_buf[8192];
static size_t tx_len;

static void flush_tx(void)
{
    while (helper_fd >= 0 && tx_len > 0) {
        ssize_t n = send(helper_fd, tx_buf, tx_len, MSG_NOSIGNAL);
        if (n > 0) {
            if ((size_t)n < tx_len)
                memmove(tx_buf, tx_buf + n, tx_len - (size_t)n);
            tx_len -= (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
}

static bool send_line(const char *msg)
{
    if (helper_fd < 0 || helper_pid <= 0 || !msg)
        return false;
    flush_tx();
    size_t len = strlen(msg);
    if (len == 0)
        return true;
    if (tx_len == 0) {
        size_t off = 0;
        while (off < len) {
            ssize_t n = send(helper_fd, msg + off, len - off, MSG_NOSIGNAL);
            if (n > 0) {
                off += (size_t)n;
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                size_t rem = len - off;
                if (rem <= sizeof(tx_buf)) {
                    memcpy(tx_buf, msg + off, rem);
                    tx_len = rem;
                    return true;
                }
                return false;
            } else {
                return false;
            }
        }
        return true;
    }
    if (tx_len + len > sizeof(tx_buf))
        return false;
    memcpy(tx_buf + tx_len, msg, len);
    tx_len += len;
    flush_tx();
    return true;
}

static char *next_field(char **cursor)
{
    if (!cursor || !*cursor)
        return NULL;
    char *start = *cursor;
    char *tab = strchr(start, '\t');
    if (tab) {
        *tab = '\0';
        *cursor = tab + 1;
    } else {
        *cursor = NULL;
    }
    return start;
}

static void dispatch_line(char *raw)
{
    char *cursor = raw;
    char *cmd = next_field(&cursor);
    if (!cmd)
        return;

    if (strcmp(cmd, "STATUS") == 0) {
        char *msg = next_field(&cursor);
        if (msg)
            ui_set_status(msg);
    } else if (strcmp(cmd, "COOKIE") == 0) {
        char *ok = next_field(&cursor);
        char *detail = next_field(&cursor);
        ui_on_cookie_status(ok && strcmp(ok, "1") == 0, detail ? detail : "");
    } else if (strcmp(cmd, "SPOTIFY") == 0) {
        char *ok = next_field(&cursor);
        char *detail = next_field(&cursor);
        ui_on_spotify_status(ok && strcmp(ok, "1") == 0, detail ? detail : "");
    } else if (strcmp(cmd, "SOURCE") == 0) {
        char *src = next_field(&cursor);
        if (src)
            ui_on_source_changed(src);
    } else if (strcmp(cmd, "BROWSE_CLEAR") == 0) {
        char *kind = next_field(&cursor);
        char *bid = next_field(&cursor);
        ui_on_browse_clear(kind ? kind : "", bid ? bid : "");
    } else if (strcmp(cmd, "BROWSE_TRACK") == 0) {
        char *id = next_field(&cursor);
        char *title = next_field(&cursor);
        char *artist = next_field(&cursor);
        char *dur = next_field(&cursor);
        char *cached = next_field(&cursor);
        char *turl = next_field(&cursor);
        if (!id || !title || !artist)
            return;
        bitdisc_track t;
        memset(&t, 0, sizeof(t));
        snprintf(t.id, sizeof(t.id), "%s", id);
        snprintf(t.title, sizeof(t.title), "%s", title);
        snprintf(t.artist, sizeof(t.artist), "%s", artist);
        if (turl)
            snprintf(t.thumb_url, sizeof(t.thumb_url), "%s", turl);
        t.duration_sec = dur ? atoi(dur) : 0;
        t.cached = cached && strcmp(cached, "1") == 0;
        ui_on_browse_track(&t);
    } else if (strcmp(cmd, "BROWSE_ITEM") == 0) {
        char *bid = next_field(&cursor);
        char *title = next_field(&cursor);
        char *sub = next_field(&cursor);
        char *turl = next_field(&cursor);
        if (!bid || !title)
            return;
        bitdisc_item it;
        memset(&it, 0, sizeof(it));
        snprintf(it.browse_id, sizeof(it.browse_id), "%s", bid);
        snprintf(it.title, sizeof(it.title), "%s", title);
        if (sub)
            snprintf(it.subtitle, sizeof(it.subtitle), "%s", sub);
        if (turl)
            snprintf(it.thumb_url, sizeof(it.thumb_url), "%s", turl);
        ui_on_browse_item(&it);
    } else if (strcmp(cmd, "BROWSE_DONE") == 0) {
        char *kind = next_field(&cursor);
        char *count = next_field(&cursor);
        ui_on_browse_done(kind ? kind : "", count ? atoi(count) : 0);
    } else if (strcmp(cmd, "BROWSE_ERR") == 0) {
        char *kind = next_field(&cursor);
        char *msg = next_field(&cursor);
        ui_on_browse_error(kind ? kind : "", msg ? msg : "Gagal memuat");
    } else if (strcmp(cmd, "LIKED") == 0) {
        char *id = next_field(&cursor);
        char *flag = next_field(&cursor);
        if (id && flag)
            ui_on_liked(id, strcmp(flag, "1") == 0);
    } else if (strcmp(cmd, "LIKE_ERR") == 0) {
        char *id = next_field(&cursor);
        char *msg = next_field(&cursor);
        ui_on_like_error(id ? id : "", msg ? msg : "Gagal mengubah Disukai");
    } else if (strcmp(cmd, "SEARCH_CLEAR") == 0) {
        ui_on_search_clear();
    } else if (strcmp(cmd, "TRACK") == 0) {
        char *id = next_field(&cursor);
        char *title = next_field(&cursor);
        char *artist = next_field(&cursor);
        char *dur = next_field(&cursor);
        char *cached = next_field(&cursor);
        char *turl = next_field(&cursor);
        if (!id || !title || !artist)
            return;
        bitdisc_track t;
        memset(&t, 0, sizeof(t));
        snprintf(t.id, sizeof(t.id), "%s", id);
        snprintf(t.title, sizeof(t.title), "%s", title);
        snprintf(t.artist, sizeof(t.artist), "%s", artist);
        if (turl)
            snprintf(t.thumb_url, sizeof(t.thumb_url), "%s", turl);
        t.duration_sec = dur ? atoi(dur) : 0;
        t.cached = cached && strcmp(cached, "1") == 0;
        ui_on_search_track(&t);
    } else if (strcmp(cmd, "SEARCH_DONE") == 0) {
        char *count = next_field(&cursor);
        ui_on_search_done(count ? atoi(count) : 0);
    } else if (strcmp(cmd, "SEARCH_ERR") == 0) {
        char *msg = next_field(&cursor);
        ui_on_search_error(msg ? msg : "Search failed");
    } else if (strcmp(cmd, "CACHE_CLEAR") == 0) {
        ui_on_cache_clear();
    } else if (strcmp(cmd, "CACHE_ITEM") == 0) {
        char *id = next_field(&cursor);
        char *title = next_field(&cursor);
        char *artist = next_field(&cursor);
        char *dur = next_field(&cursor);
        char *path = next_field(&cursor);
        if (!id || !title || !artist || !path)
            return;
        bitdisc_track t;
        memset(&t, 0, sizeof(t));
        snprintf(t.id, sizeof(t.id), "%s", id);
        snprintf(t.title, sizeof(t.title), "%s", title);
        snprintf(t.artist, sizeof(t.artist), "%s", artist);
        snprintf(t.path, sizeof(t.path), "%s", path);
        t.duration_sec = dur ? atoi(dur) : 0;
        t.cached = true;
        ui_on_cache_item(&t);
    } else if (strcmp(cmd, "CACHE_DONE") == 0) {
        char *count = next_field(&cursor);
        ui_on_cache_done(count ? atoi(count) : 0);
    } else if (strcmp(cmd, "SD_STATS") == 0) {
        char *songs = next_field(&cursor);
        char *folders = next_field(&cursor);
        char *artists = next_field(&cursor);
        char *albums = next_field(&cursor);
        char *playlists = next_field(&cursor);
        ui_on_sd_stats(songs ? atoi(songs) : 0, folders ? atoi(folders) : 0,
                       artists ? atoi(artists) : 0, albums ? atoi(albums) : 0,
                       playlists ? atoi(playlists) : 0);
    } else if (strcmp(cmd, "SD_CLEAR") == 0) {
        char *kind = next_field(&cursor);
        ui_on_sd_clear(kind ? kind : "");
    } else if (strcmp(cmd, "SD_ITEM") == 0) {
        char *key = next_field(&cursor);
        char *title = next_field(&cursor);
        char *sub = next_field(&cursor);
        char *sample_id = next_field(&cursor);
        if (!key || !title)
            return;
        bitdisc_item it;
        memset(&it, 0, sizeof(it));
        snprintf(it.browse_id, sizeof(it.browse_id), "%s", key);
        snprintf(it.title, sizeof(it.title), "%s", title);
        if (sub)
            snprintf(it.subtitle, sizeof(it.subtitle), "%s", sub);
        if (sample_id)
            snprintf(it.sample_id, sizeof(it.sample_id), "%s", sample_id);
        ui_on_sd_item(&it);
    } else if (strcmp(cmd, "SD_TRACK") == 0) {
        char *id = next_field(&cursor);
        char *title = next_field(&cursor);
        char *artist = next_field(&cursor);
        char *album = next_field(&cursor);
        char *dur = next_field(&cursor);
        char *path = next_field(&cursor);
        (void)album;
        if (!id || !title || !path)
            return;
        bitdisc_track t;
        memset(&t, 0, sizeof(t));
        snprintf(t.id, sizeof(t.id), "%s", id);
        snprintf(t.title, sizeof(t.title), "%s", title);
        snprintf(t.artist, sizeof(t.artist), "%s", artist ? artist : "Unknown Artist");
        snprintf(t.path, sizeof(t.path), "%s", path);
        t.duration_sec = dur ? atoi(dur) : 0;
        t.cached = true;
        ui_on_sd_track(&t);
    } else if (strcmp(cmd, "SD_LIST_DONE") == 0) {
        char *kind = next_field(&cursor);
        char *count = next_field(&cursor);
        ui_on_sd_list_done(kind ? kind : "", count ? atoi(count) : 0);
    } else if (strcmp(cmd, "PLAY_READY") == 0) {
        char *id = next_field(&cursor);
        char *title = next_field(&cursor);
        char *artist = next_field(&cursor);
        char *dur = next_field(&cursor);
        char *path = next_field(&cursor);
        char *gen_s = next_field(&cursor);
        if (!id || !title || !artist || !path)
            return;
        bitdisc_track t;
        memset(&t, 0, sizeof(t));
        snprintf(t.id, sizeof(t.id), "%s", id);
        snprintf(t.title, sizeof(t.title), "%s", title);
        snprintf(t.artist, sizeof(t.artist), "%s", artist);
        snprintf(t.path, sizeof(t.path), "%s", path);
        t.duration_sec = dur ? atoi(dur) : 0;
        t.cached = true;
        ui_on_play_ready(&t, gen_s ? (uint32_t)strtoul(gen_s, NULL, 10) : 0U);
    } else if (strcmp(cmd, "DOWNLOAD_DONE") == 0) {
        char *id = next_field(&cursor);
        char *path = next_field(&cursor);
        if (id && path)
            ui_on_download_done(id, path);
    } else if (strcmp(cmd, "PLAY_ERR") == 0) {
        char *msg = next_field(&cursor);
        ui_on_play_error(msg ? msg : "Stream error");
    } else if (strcmp(cmd, "LYRIC_CLEAR") == 0) {
        char *tid = next_field(&cursor);
        ui_on_lyric_clear(tid ? tid : "");
    } else if (strcmp(cmd, "LYRIC") == 0) {
        char *ts = next_field(&cursor);
        char *text = next_field(&cursor);
        char *tid = next_field(&cursor);
        if (ts && text)
            ui_on_lyric_line((uint32_t)strtoul(ts, NULL, 10), text, tid ? tid : "");
    } else if (strcmp(cmd, "LYRIC_DONE") == 0) {
        char *count = next_field(&cursor);
        char *synced = next_field(&cursor);
        char *tid = next_field(&cursor);
        ui_on_lyric_done(count ? atoi(count) : 0, synced && strcmp(synced, "1") == 0, tid ? tid : "");
    } else if (strcmp(cmd, "COVER") == 0) {
        char *id = next_field(&cursor);
        char *full_path = next_field(&cursor);
        char *dot_path = next_field(&cursor);
        char *wash_hex = next_field(&cursor);
        char *acc_hex = next_field(&cursor);
        if (id && full_path && dot_path && wash_hex && acc_hex) {
            uint32_t wash = (uint32_t)strtoul(wash_hex, NULL, 16);
            uint32_t acc = (uint32_t)strtoul(acc_hex, NULL, 16);
            ui_on_cover_ready(id, full_path, dot_path, wash, acc);
        }
    } else if (strcmp(cmd, "THUMB") == 0) {
        char *key = next_field(&cursor);
        char *tpath = next_field(&cursor);
        char *mpath = next_field(&cursor);
        char *whex = next_field(&cursor);
        if (key && tpath) {
            uint32_t wash = whex ? (uint32_t)strtoul(whex, NULL, 16) : 0x1E1E1E;
            ui_on_thumb_ready(key, tpath, mpath ? mpath : "", wash);
        }
    } else if (strcmp(cmd, "DIAG_INFO") == 0) {
        char *ip = next_field(&cursor);
        char *dns = next_field(&cursor);
        char *proxy_st = next_field(&cursor);
        char *ytm_st = next_field(&cursor);
        char *cache_st = next_field(&cursor);
        char *last_err = next_field(&cursor);
        ui_on_diag_info(ip ? ip : "", dns ? dns : "", proxy_st ? proxy_st : "",
                        ytm_st ? ytm_st : "", cache_st ? cache_st : "", last_err ? last_err : "");
    }
}

bool backend_start(void)
{
    if (helper_pid > 0)
        return true;
    line_len = 0;
    line_overflow = false;
    tx_len = 0;
    helper_pid = start_child("bitdisc-backend", "--serve", &helper_fd);
    if (helper_pid <= 0) {
        helper_pid = 0;
        helper_fd = -1;
        return false;
    }
    return true;
}

void backend_stop(void)
{
    if (helper_pid <= 0)
        return;
    pid_t pid = helper_pid;
    bool reaped = false;
    kill(-pid, SIGTERM);
    for (int i = 0; i < 20; ++i) {
        pid_t rc = waitpid(pid, NULL, WNOHANG);
        if (rc == pid || (rc < 0 && errno == ECHILD)) {
            reaped = true;
            break;
        }
        usleep(25000);
    }
    if (!reaped) {
        kill(-pid, SIGKILL);
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR)
            ;
    }
    helper_pid = 0;
    tx_len = 0;
    line_len = 0;
    line_overflow = false;
    if (helper_fd >= 0) {
        close(helper_fd);
        helper_fd = -1;
    }
}

static void drain_backend_rx(int fd)
{
    char chunk[1024];
    ssize_t n;
    while (helper_fd == fd && (n = recv(fd, chunk, sizeof(chunk), 0)) > 0) {
        for (ssize_t i = 0; i < n; ++i) {
            if (helper_fd != fd)
                return;
            if (chunk[i] == '\n') {
                line_buf[line_len] = '\0';
                if (!line_overflow && line_len > 0)
                    dispatch_line(line_buf);
                line_len = 0;
                line_overflow = false;
            } else if (chunk[i] != '\r') {
                if (line_len < sizeof(line_buf) - 1)
                    line_buf[line_len++] = chunk[i];
                else
                    line_overflow = true;
            }
        }
    }
}

void backend_poll(void)
{
    if (helper_pid <= 0 || helper_fd < 0)
        return;

    int fd = helper_fd;
    flush_tx();

    char chunk[1024];
    bool eof_or_err = false;
    for (;;) {
        if (helper_fd != fd)
            return;
        ssize_t n = recv(fd, chunk, sizeof(chunk), 0);
        if (n > 0) {
            for (ssize_t i = 0; i < n; ++i) {
                if (helper_fd != fd)
                    return;
                if (chunk[i] == '\n') {
                    line_buf[line_len] = '\0';
                    if (!line_overflow && line_len > 0)
                        dispatch_line(line_buf);
                    line_len = 0;
                    line_overflow = false;
                } else if (chunk[i] != '\r') {
                    if (line_len < sizeof(line_buf) - 1)
                        line_buf[line_len++] = chunk[i];
                    else
                        line_overflow = true;
                }
            }
        } else if (n == 0) {
            eof_or_err = true;
            break;
        } else if (errno == EINTR) {
            continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        } else {
            eof_or_err = true;
            break;
        }
    }

    if (helper_pid <= 0)
        return;
    pid_t done = waitpid(helper_pid, NULL, WNOHANG);
    if (done == helper_pid || (done < 0 && errno == ECHILD)) {
        if (helper_fd == fd)
            drain_backend_rx(fd);
        helper_pid = 0;
        tx_len = 0;
        if (helper_fd == fd) {
            close(helper_fd);
            helper_fd = -1;
        }
        ui_set_status("Backend stopped");
    } else if (eof_or_err) {
        backend_stop();
        ui_set_status("Backend stopped");
    }
}

static void sanitize_tab(char *dst, size_t dst_size, const char *src)
{
    size_t out = 0;
    for (size_t i = 0; src && src[i] && out + 1 < dst_size; ++i) {
        char c = src[i];
        dst[out++] = (c == '\t' || c == '\n' || c == '\r') ? ' ' : c;
    }
    dst[out] = '\0';
}

bool backend_cookie_check(void)
{
    return send_line("COOKIE_CHECK\n");
}

bool backend_set_source(const char *source)
{
    char clean[32], req[64];
    sanitize_tab(clean, sizeof(clean), source);
    if (!clean[0])
        return false;
    snprintf(req, sizeof(req), "SOURCE\t%s\n", clean);
    return send_line(req);
}

bool backend_browse(const char *kind, const char *browse_id)
{
    char ck[32], cb[192], req[256];
    sanitize_tab(ck, sizeof(ck), kind);
    sanitize_tab(cb, sizeof(cb), browse_id ? browse_id : "");
    if (!ck[0])
        return false;
    snprintf(req, sizeof(req), "BROWSE\t%s\t%s\n", ck, cb);
    return send_line(req);
}

bool backend_like(const char *video_id, bool liked)
{
    char clean[64], req[128];
    sanitize_tab(clean, sizeof(clean), video_id);
    if (!clean[0])
        return false;
    snprintf(req, sizeof(req), "LIKE\t%s\t%d\n", clean, liked ? 1 : 0);
    return send_line(req);
}

bool backend_search(const char *query)
{
    char clean[192], req[256];
    sanitize_tab(clean, sizeof(clean), query);
    if (!clean[0])
        return false;
    snprintf(req, sizeof(req), "SEARCH\t%s\n", clean);
    return send_line(req);
}

bool backend_fetch(const char *video_id, uint32_t gen)
{
    char clean[64], req[144];
    sanitize_tab(clean, sizeof(clean), video_id);
    if (!clean[0])
        return false;
    snprintf(req, sizeof(req), "FETCH\t%s\t%u\n", clean, (unsigned)gen);
    return send_line(req);
}

bool backend_prefetch(const char *video_id)
{
    char clean[64], req[128];
    sanitize_tab(clean, sizeof(clean), video_id);
    if (!clean[0])
        return false;
    snprintf(req, sizeof(req), "PREFETCH\t%s\n", clean);
    return send_line(req);
}

bool backend_cover(const char *video_id)
{
    char clean[64], req[128];
    sanitize_tab(clean, sizeof(clean), video_id);
    if (!clean[0])
        return false;
    snprintf(req, sizeof(req), "COVER\t%s\n", clean);
    return send_line(req);
}

bool backend_thumb(const char *key, const char *video_id, const char *thumb_url, bool need_mid)
{
    char ck[192], cv[64], cu[320], req[600];
    sanitize_tab(ck, sizeof(ck), key);
    sanitize_tab(cv, sizeof(cv), video_id ? video_id : "");
    sanitize_tab(cu, sizeof(cu), thumb_url ? thumb_url : "");
    if (!ck[0])
        return false;
    snprintf(req, sizeof(req), "THUMB\t%s\t%s\t%s\t%d\n", ck, cv, cu, need_mid ? 1 : 0);
    return send_line(req);
}

bool backend_lyrics(const char *artist, const char *title, int duration_sec, const char *track_id)
{
    char ca[128], ct[160], cid[48], req[420];
    sanitize_tab(ca, sizeof(ca), artist);
    sanitize_tab(ct, sizeof(ct), title);
    sanitize_tab(cid, sizeof(cid), track_id ? track_id : "");
    if (!ct[0])
        return false;
    snprintf(req, sizeof(req), "LYRICS\t%s\t%s\t%d\t%s\n", ca, ct, duration_sec > 0 ? duration_sec : 0, cid);
    return send_line(req);
}

bool backend_sd_scan(void)
{
    return send_line("SD_SCAN\n");
}

bool backend_sd_browse(const char *kind, const char *key)
{
    char ck[32], ckey[256], req[320];
    sanitize_tab(ck, sizeof(ck), kind);
    sanitize_tab(ckey, sizeof(ckey), key ? key : "");
    if (!ck[0])
        return false;
    snprintf(req, sizeof(req), "SD_BROWSE\t%s\t%s\n", ck, ckey);
    return send_line(req);
}

bool backend_refresh_cache(void)
{
    return send_line("CACHE\n");
}

bool backend_run_diag(void)
{
    return send_line("DIAG\n");
}
