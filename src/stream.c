#include "stream.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static pid_t helper_pid;
static int helper_fd = -1;
static void (*on_change)(void);

static char line_buf[4096];
static size_t line_len;
static bool line_overflow;
static char tx_buf[32768];
static size_t tx_len;

static bool ui_dirty;
static bool cover_changed;

/* Status */
static bool yt_ok, sp_ok;
static char yt_detail[160], sp_detail[160], status_text[160];

/* Browse */
static char browse_kind[64], req_browse_kind[64], req_browse_bid[192], resp_browse_kind[64], browse_err[192];
static bool browse_loading;
static stream_item items[STREAM_MAX_ITEMS];
static int item_count;
static stream_track browse_tracks[STREAM_MAX_TRACKS];
static int btrack_count;

/* Search */
static char search_query[192], search_err[192];
static char search_artist_name[96], search_artist_thumb[256], search_artist_bid[96];
static bool search_loading;
static stream_track search_tracks[STREAM_MAX_TRACKS];
static int strack_count;

/* Queue */
static stream_track q_tracks[STREAM_MAX_TRACKS];
static int q_order[STREAM_MAX_TRACKS];
static int q_count;
static int q_pos = -1;
static bool q_shuffle;
static int q_repeat; /* 0 off, 1 all, 2 one */

/* Playback event mailbox */
static bool has_play_ready;
static stream_track ready_track;
static uint32_t ready_gen;
static bool has_play_err;
static char play_err_msg[192];
static bool has_like_notice;
static char like_notice_msg[160];
static bool has_pl_notice;
static char pl_notice_msg[160];
static char meta_vid[32], meta_album_name[128], meta_album_bid[96], meta_artist_name[96], meta_artist_bid[96];

/* Lyrics mailbox */
typedef struct {
    int32_t at_ms;
    char text[160];
} slyric_row;

static slyric_row lyr_rows[STREAM_MAX_LYRICS];
static int lyr_count;
static bool lyr_synced;
static bool lyr_done;
static bool lyr_ready;
static char lyr_tid[48];

/* Active cover buffers */
static uint32_t *cov_full;
static uint32_t *cov_dot;
static cover cov_obj;
static char cov_id[48];

/* 24-slot LRU 52x52 thumbnail pool for YT Music / Spotify list covers */
#define STREAM_THUMB_SLOTS 24
typedef struct {
    char key[192];
    uint64_t id;
    uint32_t *pixels;
    bool loaded;
    bool pending;
    bool failed;
    uint64_t used_seq;
} stream_thumb_slot;

static stream_thumb_slot thumbs[STREAM_THUMB_SLOTS];
static uint64_t thumb_seq;

static uint64_t hash_key_ext(const char *key)
{
    uint64_t h = 1469598103934665603ULL;
    for (const unsigned char *p = (const unsigned char *)key; p && *p; ++p) {
        h ^= *p;
        h *= 1099511628211ULL;
    }
    return h | (1ULL << 63);
}

static stream_thumb_slot *find_thumb_by_key(const char *key)
{
    for (int i = 0; i < STREAM_THUMB_SLOTS; ++i)
        if (thumbs[i].key[0] && strcmp(thumbs[i].key, key) == 0)
            return &thumbs[i];
    return NULL;
}

static stream_thumb_slot *alloc_thumb_slot(const char *key, uint64_t id)
{
    int best = 0;
    for (int i = 0; i < STREAM_THUMB_SLOTS; ++i) {
        if (!thumbs[i].key[0]) {
            best = i;
            break;
        }
        if (thumbs[i].used_seq < thumbs[best].used_seq)
            best = i;
    }
    free(thumbs[best].pixels);
    memset(&thumbs[best], 0, sizeof(thumbs[best]));
    snprintf(thumbs[best].key, sizeof(thumbs[best].key), "%s", key);
    thumbs[best].id = id;
    thumbs[best].used_seq = ++thumb_seq;
    return &thumbs[best];
}

static void notify(void)
{
    ui_dirty = true;
    if (on_change)
        on_change();
}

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
    if (!len)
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

static void sanitize_tab(char *dst, size_t dst_size, const char *src)
{
    size_t out = 0;
    for (size_t i = 0; src && src[i] && out + 1 < dst_size; ++i) {
        char c = src[i];
        dst[out++] = (c == '\t' || c == '\n' || c == '\r') ? ' ' : c;
    }
    dst[out] = '\0';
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

static bool load_raw_argb(const char *path, int dim, uint32_t **dst)
{
    if (!path || !path[0] || dim <= 0)
        return false;
    size_t expect = (size_t)dim * (size_t)dim * 4U;
    struct stat st;
    if (stat(path, &st) != 0 || (size_t)st.st_size != expect)
        return false;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    uint32_t *buf = malloc(expect);
    if (!buf) {
        close(fd);
        return false;
    }
    size_t got = 0;
    while (got < expect) {
        ssize_t n = read(fd, (uint8_t *)buf + got, expect - got);
        if (n > 0)
            got += (size_t)n;
        else if (n < 0 && errno == EINTR)
            continue;
        else
            break;
    }
    close(fd);
    if (got != expect) {
        free(buf);
        return false;
    }
    free(*dst);
    *dst = buf;
    return true;
}

static uint32_t dim_of(uint32_t c, int pct)
{
    uint32_t r = ((c >> 16) & 0xFFU) * (uint32_t)pct / 100U;
    uint32_t g = ((c >> 8) & 0xFFU) * (uint32_t)pct / 100U;
    uint32_t b = (c & 0xFFU) * (uint32_t)pct / 100U;
    return (r << 16) | (g << 8) | b;
}

static void update_track_path(stream_track *arr, int count, const char *id, const char *path)
{
    for (int i = 0; i < count; ++i) {
        if (strcmp(arr[i].id, id) == 0) {
            snprintf(arr[i].path, sizeof(arr[i].path), "%s", path);
            arr[i].cached = true;
        }
    }
}

static const char *strip_kind_prefix(const char *k)
{
    if (!k)
        return "";
    if (strncmp(k, "yt_", 3) == 0 || strncmp(k, "sp_", 3) == 0)
        return k + 3;
    return k;
}

static bool is_track_kind(const char *nk)
{
    return strcmp(nk, "liked") == 0 || strcmp(nk, "tracks") == 0 ||
           strcmp(nk, "home") == 0 || strcmp(nk, "history") == 0;
}

static void dispatch_line(char *raw)
{
    char *cur = raw;
    char *cmd = next_field(&cur);
    if (!cmd)
        return;

    if (strcmp(cmd, "STATUS") == 0) {
        char *msg = next_field(&cur);
        if (msg) {
            snprintf(status_text, sizeof(status_text), "%s", msg);
            notify();
        }
    } else if (strcmp(cmd, "COOKIE") == 0) {
        char *ok = next_field(&cur);
        char *detail = next_field(&cur);
        yt_ok = ok && strcmp(ok, "1") == 0;
        snprintf(yt_detail, sizeof(yt_detail), "%s", detail ? detail : "");
        notify();
    } else if (strcmp(cmd, "SPOTIFY") == 0) {
        char *ok = next_field(&cur);
        char *detail = next_field(&cur);
        sp_ok = ok && strcmp(ok, "1") == 0;
        snprintf(sp_detail, sizeof(sp_detail), "%s", detail ? detail : "");
        notify();
    } else if (strcmp(cmd, "BROWSE_CLEAR") == 0) {
        char *kind = next_field(&cur);
        char *bid = next_field(&cur);
        const char *nk = strip_kind_prefix(kind ? kind : "");
        if ((nk[0] && req_browse_kind[0] && strcmp(nk, req_browse_kind) != 0) ||
            (req_browse_bid[0] && bid && bid[0] && strcmp(bid, req_browse_bid) != 0)) {
            snprintf(resp_browse_kind, sizeof(resp_browse_kind), "__stale__");
            return;
        }
        snprintf(resp_browse_kind, sizeof(resp_browse_kind), "%s", nk);
        if (kind)
            snprintf(browse_kind, sizeof(browse_kind), "%s", kind);
        item_count = 0;
        btrack_count = 0;
        browse_err[0] = '\0';
        browse_loading = true;
        notify();
    } else if (strcmp(cmd, "BROWSE_ITEM") == 0) {
        if (strcmp(resp_browse_kind, "__stale__") == 0)
            return;
        char *bid = next_field(&cur);
        char *title = next_field(&cur);
        char *sub = next_field(&cur);
        char *turl = next_field(&cur);
        if (bid && title && item_count < STREAM_MAX_ITEMS) {
            stream_item *it = &items[item_count++];
            memset(it, 0, sizeof(*it));
            snprintf(it->browse_id, sizeof(it->browse_id), "%s", bid);
            snprintf(it->title, sizeof(it->title), "%s", title);
            if (sub)
                snprintf(it->subtitle, sizeof(it->subtitle), "%s", sub);
            if (turl)
                snprintf(it->thumb_url, sizeof(it->thumb_url), "%s", turl);
        }
    } else if (strcmp(cmd, "BROWSE_TRACK") == 0) {
        if (strcmp(resp_browse_kind, "__stale__") == 0)
            return;
        char *id = next_field(&cur);
        char *title = next_field(&cur);
        char *artist = next_field(&cur);
        char *dur = next_field(&cur);
        char *cached = next_field(&cur);
        char *turl = next_field(&cur);
        if (id && title && artist && btrack_count < STREAM_MAX_TRACKS) {
            stream_track *t = &browse_tracks[btrack_count++];
            memset(t, 0, sizeof(*t));
            snprintf(t->id, sizeof(t->id), "%s", id);
            snprintf(t->title, sizeof(t->title), "%s", title);
            snprintf(t->artist, sizeof(t->artist), "%s", artist);
            if (turl)
                snprintf(t->thumb_url, sizeof(t->thumb_url), "%s", turl);
            t->duration_sec = dur ? atoi(dur) : 0;
            t->cached = cached && strcmp(cached, "1") == 0;
        }
    } else if (strcmp(cmd, "BROWSE_DONE") == 0) {
        char *kind = next_field(&cur);
        const char *nk = strip_kind_prefix(kind ? kind : "");
        if ((nk[0] && req_browse_kind[0] && strcmp(nk, req_browse_kind) != 0) ||
            strcmp(resp_browse_kind, "__stale__") == 0)
            return;
        browse_loading = false;
        notify();
    } else if (strcmp(cmd, "BROWSE_ERR") == 0) {
        char *kind = next_field(&cur);
        char *msg = next_field(&cur);
        const char *nk = strip_kind_prefix(kind ? kind : "");
        if (nk[0] && req_browse_kind[0] && strcmp(nk, req_browse_kind) != 0)
            return;
        browse_loading = false;
        snprintf(browse_err, sizeof(browse_err), "%s", msg ? msg : "Gagal memuat");
        notify();
    } else if (strcmp(cmd, "SEARCH_CLEAR") == 0) {
        strack_count = 0;
        search_err[0] = '\0';
        search_artist_name[0] = '\0';
        search_artist_thumb[0] = '\0';
        search_artist_bid[0] = '\0';
        search_loading = true;
        notify();
    } else if (strcmp(cmd, "SEARCH_ARTIST") == 0) {
        char *name = next_field(&cur);
        char *turl = next_field(&cur);
        char *bid = next_field(&cur);
        snprintf(search_artist_name, sizeof(search_artist_name), "%s", name ? name : "");
        snprintf(search_artist_thumb, sizeof(search_artist_thumb), "%s", turl ? turl : "");
        snprintf(search_artist_bid, sizeof(search_artist_bid), "%s", bid ? bid : "");
        notify();
    } else if (strcmp(cmd, "TRACK") == 0) {
        char *id = next_field(&cur);
        char *title = next_field(&cur);
        char *artist = next_field(&cur);
        char *dur = next_field(&cur);
        char *cached = next_field(&cur);
        char *turl = next_field(&cur);
        if (id && title && artist && strack_count < STREAM_MAX_TRACKS) {
            stream_track *t = &search_tracks[strack_count++];
            memset(t, 0, sizeof(*t));
            snprintf(t->id, sizeof(t->id), "%s", id);
            snprintf(t->title, sizeof(t->title), "%s", title);
            snprintf(t->artist, sizeof(t->artist), "%s", artist);
            if (turl)
                snprintf(t->thumb_url, sizeof(t->thumb_url), "%s", turl);
            t->duration_sec = dur ? atoi(dur) : 0;
            t->cached = cached && strcmp(cached, "1") == 0;
        }
    } else if (strcmp(cmd, "SEARCH_DONE") == 0) {
        search_loading = false;
        notify();
    } else if (strcmp(cmd, "SEARCH_ERR") == 0) {
        char *msg = next_field(&cur);
        search_loading = false;
        snprintf(search_err, sizeof(search_err), "%s", msg ? msg : "Gagal mencari");
        notify();
    } else if (strcmp(cmd, "PLAY_READY") == 0) {
        char *id = next_field(&cur);
        char *title = next_field(&cur);
        char *artist = next_field(&cur);
        char *dur = next_field(&cur);
        char *path = next_field(&cur);
        char *gen_s = next_field(&cur);
        if (!id || !title || !artist || !path)
            return;
        memset(&ready_track, 0, sizeof(ready_track));
        snprintf(ready_track.id, sizeof(ready_track.id), "%s", id);
        snprintf(ready_track.title, sizeof(ready_track.title), "%s", title);
        snprintf(ready_track.artist, sizeof(ready_track.artist), "%s", artist);
        snprintf(ready_track.path, sizeof(ready_track.path), "%s", path);
        ready_track.duration_sec = dur ? atoi(dur) : 0;
        ready_track.cached = true;
        ready_gen = gen_s ? (uint32_t)strtoul(gen_s, NULL, 10) : 0U;
        has_play_ready = true;
        notify();
    } else if (strcmp(cmd, "DOWNLOAD_DONE") == 0) {
        char *id = next_field(&cur);
        char *path = next_field(&cur);
        if (id && path) {
            update_track_path(browse_tracks, btrack_count, id, path);
            update_track_path(search_tracks, strack_count, id, path);
            update_track_path(q_tracks, q_count, id, path);
        }
    } else if (strcmp(cmd, "PLAY_ERR") == 0) {
        char *msg = next_field(&cur);
        snprintf(play_err_msg, sizeof(play_err_msg), "%s", msg ? msg : "Gagal memutar stream");
        has_play_err = true;
        notify();
    } else if (strcmp(cmd, "LIKED") == 0) {
        char *id = next_field(&cur);
        char *flag = next_field(&cur);
        if (id && flag) {
            bool liked = strcmp(flag, "1") == 0;
            stream_queue_update_liked(id, liked);
            snprintf(like_notice_msg, sizeof(like_notice_msg), "%s", liked ? "Disukai di YT Music" : "Dihapus dari Disukai");
            has_like_notice = true;
            notify();
        }
    } else if (strcmp(cmd, "LIKE_ERR") == 0) {
        char *id = next_field(&cur);
        char *msg = next_field(&cur);
        (void)id;
        snprintf(like_notice_msg, sizeof(like_notice_msg), "%s", msg ? msg : "Gagal mengubah Disukai");
        has_like_notice = true;
        notify();
    } else if (strcmp(cmd, "PL_ADDED") == 0) {
        snprintf(pl_notice_msg, sizeof(pl_notice_msg), "Ditambahkan ke playlist");
        has_pl_notice = true;
        notify();
    } else if (strcmp(cmd, "PL_ERR") == 0) {
        char *msg = next_field(&cur);
        snprintf(pl_notice_msg, sizeof(pl_notice_msg), "%s", msg ? msg : "Gagal tambah playlist");
        has_pl_notice = true;
        notify();
    } else if (strcmp(cmd, "TRACK_META") == 0) {
        char *vid = next_field(&cur);
        char *aname = next_field(&cur);
        char *abid = next_field(&cur);
        char *rname = next_field(&cur);
        char *rbid = next_field(&cur);
        if (vid && vid[0]) {
            snprintf(meta_vid, sizeof(meta_vid), "%s", vid);
            snprintf(meta_album_name, sizeof(meta_album_name), "%s", aname ? aname : "");
            snprintf(meta_album_bid, sizeof(meta_album_bid), "%s", abid ? abid : "");
            snprintf(meta_artist_name, sizeof(meta_artist_name), "%s", rname ? rname : "");
            snprintf(meta_artist_bid, sizeof(meta_artist_bid), "%s", rbid ? rbid : "");
            notify();
        }
    } else if (strcmp(cmd, "LYRIC_CLEAR") == 0) {
        char *tid = next_field(&cur);
        lyr_count = 0;
        lyr_synced = false;
        lyr_done = false;
        lyr_ready = false;
        snprintf(lyr_tid, sizeof(lyr_tid), "%s", tid ? tid : "");
    } else if (strcmp(cmd, "LYRIC") == 0) {
        char *ts = next_field(&cur);
        char *text = next_field(&cur);
        char *tid = next_field(&cur);
        if (ts && text && lyr_count < STREAM_MAX_LYRICS) {
            if (tid && tid[0] && lyr_tid[0] && strcmp(tid, lyr_tid) != 0)
                return;
            lyr_rows[lyr_count].at_ms = (int32_t)strtoul(ts, NULL, 10);
            snprintf(lyr_rows[lyr_count].text, sizeof(lyr_rows[lyr_count].text), "%s", text);
            ++lyr_count;
        }
    } else if (strcmp(cmd, "LYRIC_DONE") == 0) {
        char *cnt = next_field(&cur);
        char *sync = next_field(&cur);
        char *tid = next_field(&cur);
        (void)cnt;
        if (tid && tid[0] && lyr_tid[0] && strcmp(tid, lyr_tid) != 0)
            return;
        lyr_synced = sync && strcmp(sync, "1") == 0;
        lyr_done = true;
        lyr_ready = true;
        notify();
    } else if (strcmp(cmd, "COVER") == 0) {
        char *id = next_field(&cur);
        char *full_path = next_field(&cur);
        char *dot_path = next_field(&cur);
        char *wash_hex = next_field(&cur);
        char *acc_hex = next_field(&cur);
        if (!id || !full_path || !dot_path)
            return;
        uint32_t *new_full = NULL, *new_dot = NULL;
        if (load_raw_argb(full_path, COVER_FULL, &new_full)) {
            load_raw_argb(dot_path, COVER_DOT, &new_dot);
            free(cov_full);
            free(cov_dot);
            cov_full = new_full;
            cov_dot = new_dot;
            uint32_t wash = wash_hex ? (uint32_t)strtoul(wash_hex, NULL, 16) : 0x1A181C;
            uint32_t acc = acc_hex ? (uint32_t)strtoul(acc_hex, NULL, 16) : 0xD8D8D8;
            memset(&cov_obj, 0, sizeof(cov_obj));
            cov_obj.full = cov_full;
            cov_obj.dot = cov_dot;
            cov_obj.colors.ground = dim_of(wash, 34);
            cov_obj.colors.wash = wash;
            cov_obj.colors.accent = acc;
            cov_obj.colors.ink = 0xFFFFFF;
            cov_obj.colors.dim = 0xC8C4C8;
            snprintf(cov_id, sizeof(cov_id), "%s", id);
            cover_changed = true;
            notify();
        }
    } else if (strcmp(cmd, "THUMB") == 0) {
        char *key = next_field(&cur);
        char *tpath = next_field(&cur);
        if (!key || !tpath)
            return;
        stream_thumb_slot *s = find_thumb_by_key(key);
        if (!s)
            return;
        s->pending = false;
        uint32_t *px = NULL;
        if (load_raw_argb(tpath, COVER_THUMB, &px)) {
            free(s->pixels);
            s->pixels = px;
            s->loaded = true;
            s->failed = false;
            s->used_seq = ++thumb_seq;
            cover_changed = true;
            notify();
        } else {
            s->failed = true;
        }
    } else if (strcmp(cmd, "THUMB_ERR") == 0) {
        char *key = next_field(&cur);
        if (!key)
            return;
        stream_thumb_slot *s = find_thumb_by_key(key);
        if (s) {
            s->pending = false;
            s->failed = true;
        }
    }
}

static pid_t spawn_backend(const char *app_dir, int *out_fd)
{
    char bin[700];
    snprintf(bin, sizeof(bin), "%s/bitdisc-backend", app_dir);
    if (access(bin, X_OK) != 0) {
        snprintf(status_text, sizeof(status_text), "bitdisc-backend tidak ditemukan");
        return -1;
    }
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) < 0)
        return -1;
    pid_t pid = fork();
    if (pid < 0) {
        close(sv[0]);
        close(sv[1]);
        return -1;
    }
    if (pid == 0) {
        setpgid(0, 0);
        if (sv[1] != 0)
            dup2(sv[1], 0);
        if (sv[1] != 1)
            dup2(sv[1], 1);
        if (sv[1] > 1) {
            close(sv[1]);
        } else {
            fcntl(sv[1], F_SETFD, 0);
        }
        close(sv[0]);
        int logfd = open("/tmp/sdcard/bitdisc_backend.log", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (logfd >= 0) {
            dup2(logfd, 2);
            if (logfd > 2)
                close(logfd);
        }
        char *args[] = {bin, "--serve", NULL};
        execv(bin, args);
        _exit(127);
    }
    close(sv[1]);
    int flags = fcntl(sv[0], F_GETFL, 0);
    if (flags >= 0)
        fcntl(sv[0], F_SETFL, flags | O_NONBLOCK);
    *out_fd = sv[0];
    return pid;
}

bool stream_start(const char *app_dir, void (*changed)(void))
{
    on_change = changed;
    if (helper_pid > 0)
        return true;
    line_len = 0;
    line_overflow = false;
    tx_len = 0;
    yt_ok = sp_ok = false;
    snprintf(yt_detail, sizeof(yt_detail), "Memeriksa...");
    snprintf(sp_detail, sizeof(sp_detail), "Memeriksa...");
    helper_pid = spawn_backend(app_dir, &helper_fd);
    if (helper_pid <= 0) {
        helper_pid = 0;
        helper_fd = -1;
        return false;
    }
    send_line("COOKIE_CHECK\n");
    return true;
}

void stream_signal_stop(void)
{
    if (helper_pid > 0)
        kill(-helper_pid, SIGTERM);
}

void stream_stop(void)
{
    if (helper_pid > 0) {
        pid_t pid = helper_pid;
        bool reaped = false;
        kill(-pid, SIGTERM);
        for (int i = 0; i < 6; ++i) {
            pid_t rc = waitpid(pid, NULL, WNOHANG);
            if (rc == pid || (rc < 0 && errno == ECHILD)) {
                reaped = true;
                break;
            }
            usleep(20000);
        }
        if (!reaped) {
            kill(-pid, SIGKILL);
            while (waitpid(pid, NULL, 0) < 0 && errno == EINTR)
                ;
        }
        helper_pid = 0;
    }
    if (helper_fd >= 0) {
        close(helper_fd);
        helper_fd = -1;
    }
    tx_len = 0;
    line_len = 0;
    line_overflow = false;
    free(cov_full);
    free(cov_dot);
    cov_full = cov_dot = NULL;
    cov_id[0] = '\0';
    stream_thumb_clear();
}

static void drain_rx(int fd)
{
    char chunk[1024];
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
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return;
        } else {
            break;
        }
    }
}

void stream_poll(void)
{
    if (helper_pid <= 0 || helper_fd < 0)
        return;
    int fd = helper_fd;
    flush_tx();
    drain_rx(fd);
    if (helper_pid <= 0)
        return;
    pid_t done = waitpid(helper_pid, NULL, WNOHANG);
    if (done == helper_pid || (done < 0 && errno == ECHILD)) {
        if (helper_fd == fd) {
            drain_rx(fd);
            close(helper_fd);
            helper_fd = -1;
        }
        helper_pid = 0;
        tx_len = 0;
        snprintf(status_text, sizeof(status_text), "Backend berhenti");
        notify();
    }
}

int stream_fd(void) { return helper_fd; }
bool stream_busy(void) { return browse_loading || search_loading || tx_len > 0; }

bool stream_cookie_check(void) { return send_line("COOKIE_CHECK\n"); }

bool stream_browse(const char *kind, const char *browse_id)
{
    char ck[48], cb[192], req[280];
    sanitize_tab(ck, sizeof(ck), kind);
    sanitize_tab(cb, sizeof(cb), browse_id ? browse_id : "");
    if (!ck[0])
        return false;
    const char *nk = strip_kind_prefix(ck);
    snprintf(req_browse_kind, sizeof(req_browse_kind), "%s", nk);
    snprintf(req_browse_bid, sizeof(req_browse_bid), "%s", cb);
    snprintf(resp_browse_kind, sizeof(resp_browse_kind), "__stale__");
    if (is_track_kind(nk))
        btrack_count = 0;
    else
        item_count = 0;
    browse_loading = true;
    browse_err[0] = '\0';
    snprintf(browse_kind, sizeof(browse_kind), "%s", ck);
    snprintf(req, sizeof(req), "BROWSE\t%s\t%s\n", ck, cb);
    if (!send_line(req)) {
        browse_loading = false;
        snprintf(browse_err, sizeof(browse_err), "Koneksi backend putus");
        notify();
        return false;
    }
    return true;
}

bool stream_search(const char *query)
{
    char cq[192], req[256];
    sanitize_tab(cq, sizeof(cq), query);
    if (!cq[0])
        return false;
    snprintf(search_query, sizeof(search_query), "%s", cq);
    strack_count = 0;
    search_err[0] = '\0';
    search_artist_name[0] = '\0';
    search_artist_thumb[0] = '\0';
    search_artist_bid[0] = '\0';
    search_loading = true;
    snprintf(req, sizeof(req), "SEARCH\t%s\n", cq);
    return send_line(req);
}

bool stream_fetch(const char *video_id, uint32_t gen)
{
    char cid[64], req[144];
    sanitize_tab(cid, sizeof(cid), video_id);
    if (!cid[0])
        return false;
    has_play_ready = false;
    has_play_err = false;
    snprintf(req, sizeof(req), "FETCH\t%s\t%u\n", cid, (unsigned)gen);
    return send_line(req);
}

bool stream_prefetch(const char *video_id)
{
    char cid[64], req[128];
    sanitize_tab(cid, sizeof(cid), video_id);
    if (!cid[0])
        return false;
    snprintf(req, sizeof(req), "PREFETCH\t%s\n", cid);
    return send_line(req);
}

bool stream_cover(const char *video_id)
{
    char cid[64], req[128];
    sanitize_tab(cid, sizeof(cid), video_id);
    if (!cid[0])
        return false;
    snprintf(req, sizeof(req), "COVER\t%s\n", cid);
    return send_line(req);
}

uint64_t stream_thumb_id(const char *key, const char *video_id, const char *thumb_url)
{
    if (!key || !key[0])
        return 0;
    char ck[192], cv[64], cu[320];
    sanitize_tab(ck, sizeof(ck), key);
    sanitize_tab(cv, sizeof(cv), video_id ? video_id : "");
    sanitize_tab(cu, sizeof(cu), thumb_url ? thumb_url : "");
    if (!ck[0] || (!cv[0] && !cu[0]))
        return 0;
    uint64_t id = hash_key_ext(ck);
    stream_thumb_slot *s = find_thumb_by_key(ck);
    if (s) {
        s->used_seq = ++thumb_seq;
        return s->id;
    }
    s = alloc_thumb_slot(ck, id);
    s->pending = true;
    char req[620];
    snprintf(req, sizeof(req), "THUMB\t%s\t%s\t%s\t0\n", ck, cv, cu);
    if (!send_line(req)) {
        s->pending = false;
        s->failed = true;
    }
    return id;
}

const uint32_t *stream_thumb_lookup(uint64_t id)
{
    if (!(id & (1ULL << 63)))
        return NULL;
    for (int i = 0; i < STREAM_THUMB_SLOTS; ++i) {
        if (thumbs[i].id == id && thumbs[i].loaded && thumbs[i].pixels) {
            thumbs[i].used_seq = ++thumb_seq;
            return thumbs[i].pixels;
        }
    }
    return NULL;
}

void stream_thumb_clear(void)
{
    for (int i = 0; i < STREAM_THUMB_SLOTS; ++i)
        free(thumbs[i].pixels);
    memset(thumbs, 0, sizeof(thumbs));
}

bool stream_lyrics(const char *artist, const char *title, int duration_sec, const char *track_id)
{
    char ca[128], ct[160], cid[48], req[420];
    sanitize_tab(ca, sizeof(ca), artist ? artist : "");
    sanitize_tab(ct, sizeof(ct), title ? title : "");
    sanitize_tab(cid, sizeof(cid), track_id ? track_id : "");
    if (!ct[0])
        return false;
    lyr_count = 0;
    lyr_done = false;
    lyr_ready = false;
    snprintf(lyr_tid, sizeof(lyr_tid), "%s", cid);
    snprintf(req, sizeof(req), "LYRICS\t%s\t%s\t%d\t%s\n", ca, ct, duration_sec > 0 ? duration_sec : 0, cid);
    return send_line(req);
}

bool stream_like(const char *video_id, bool liked)
{
    char cid[64], req[128];
    sanitize_tab(cid, sizeof(cid), video_id);
    if (!cid[0])
        return false;
    snprintf(req, sizeof(req), "LIKE\t%s\t%d\n", cid, liked ? 1 : 0);
    return send_line(req);
}

bool stream_add_to_playlist(const char *playlist_id, const char *video_id)
{
    char cp[192], cv[64], req[300];
    sanitize_tab(cp, sizeof(cp), playlist_id);
    sanitize_tab(cv, sizeof(cv), video_id);
    if (!cp[0] || !cv[0])
        return false;
    snprintf(req, sizeof(req), "ADD_TO_PL\t%s\t%s\n", cp, cv);
    return send_line(req);
}

bool stream_track_meta(const char *video_id)
{
    char cv[64], req[128];
    sanitize_tab(cv, sizeof(cv), video_id);
    if (!cv[0])
        return false;
    snprintf(req, sizeof(req), "TRACK_META\t%s\n", cv);
    return send_line(req);
}

bool stream_yt_ok(void) { return yt_ok; }
const char *stream_yt_detail(void) { return yt_detail; }
bool stream_sp_ok(void) { return sp_ok; }
const char *stream_sp_detail(void) { return sp_detail; }
const char *stream_status(void) { return status_text; }

const char *stream_browse_kind(void) { return browse_kind; }
bool stream_browse_loading(void) { return browse_loading; }
const char *stream_browse_error(void) { return browse_err; }
int stream_item_count(void) { return item_count; }
const stream_item *stream_item_at(int i) { return (i >= 0 && i < item_count) ? &items[i] : NULL; }
int stream_track_count(void) { return btrack_count; }
const stream_track *stream_track_at(int i) { return (i >= 0 && i < btrack_count) ? &browse_tracks[i] : NULL; }

const char *stream_search_query(void) { return search_query; }
const char *stream_search_artist_name(void) { return search_artist_name; }
const char *stream_search_artist_thumb(void) { return search_artist_thumb; }
const char *stream_search_artist_bid(void) { return search_artist_bid; }
bool stream_search_loading(void) { return search_loading; }
const char *stream_search_error(void) { return search_err; }
int stream_search_count(void) { return strack_count; }
const stream_track *stream_search_at(int i) { return (i >= 0 && i < strack_count) ? &search_tracks[i] : NULL; }

bool stream_take_play_ready(stream_track *out, uint32_t *gen_out)
{
    if (!has_play_ready)
        return false;
    has_play_ready = false;
    if (out)
        *out = ready_track;
    if (gen_out)
        *gen_out = ready_gen;
    return true;
}

bool stream_take_play_error(char *buf, size_t size)
{
    if (!has_play_err)
        return false;
    has_play_err = false;
    if (buf && size)
        snprintf(buf, size, "%s", play_err_msg);
    return true;
}

bool stream_take_like_notice(char *buf, size_t size)
{
    if (!has_like_notice)
        return false;
    has_like_notice = false;
    if (buf && size)
        snprintf(buf, size, "%s", like_notice_msg);
    return true;
}

bool stream_take_pl_notice(char *buf, size_t size)
{
    if (!has_pl_notice)
        return false;
    has_pl_notice = false;
    if (buf && size)
        snprintf(buf, size, "%s", pl_notice_msg);
    return true;
}

const char *stream_meta_id(void) { return meta_vid; }
const char *stream_meta_album_name(void) { return meta_album_name; }
const char *stream_meta_album_bid(void) { return meta_album_bid; }
const char *stream_meta_artist_name(void) { return meta_artist_name; }
const char *stream_meta_artist_bid(void) { return meta_artist_bid; }

lrc *stream_take_lrc(const char *track_id, bool *done_out)
{
    if (done_out)
        *done_out = false;
    if (!lyr_ready)
        return NULL;
    lyr_ready = false;
    if (track_id && track_id[0] && lyr_tid[0] && strcmp(track_id, lyr_tid) != 0)
        return NULL;
    if (done_out)
        *done_out = true;
    if (lyr_count <= 0)
        return NULL;
    lrc *res = calloc(1, sizeof(*res));
    if (!res)
        return NULL;
    size_t total_mem = 0;
    for (int i = 0; i < lyr_count; ++i)
        total_mem += strlen(lyr_rows[i].text) + 1;
    res->memory = malloc(total_mem ? total_mem : 1);
    res->lines = calloc((size_t)lyr_count, sizeof(*res->lines));
    if (!res->memory || !res->lines) {
        lrc_free(res);
        return NULL;
    }
    char *p = res->memory;
    for (int i = 0; i < lyr_count; ++i) {
        size_t len = strlen(lyr_rows[i].text) + 1;
        memcpy(p, lyr_rows[i].text, len);
        res->lines[i].at_ms = lyr_rows[i].at_ms;
        res->lines[i].text = p;
        p += len;
    }
    res->count = lyr_count;
    res->plain = !lyr_synced;
    return res;
}

bool stream_cover_dirty(void)
{
    bool v = cover_changed;
    cover_changed = false;
    return v;
}

const cover *stream_get_cover(const char *track_id)
{
    if (!cov_full || !track_id || !track_id[0] || strcmp(cov_id, track_id) != 0)
        return NULL;
    return &cov_obj;
}

static void rebuild_order(int keep_idx)
{
    for (int i = 0; i < q_count; ++i)
        q_order[i] = i;
    if (!q_shuffle || q_count <= 1) {
        q_pos = (keep_idx >= 0 && keep_idx < q_count) ? keep_idx : (q_count ? 0 : -1);
        return;
    }
    int cur = (keep_idx >= 0 && keep_idx < q_count) ? keep_idx : 0;
    int tmp = q_order[0];
    q_order[0] = cur;
    q_order[cur] = tmp;
    for (int i = q_count - 1; i > 1; --i) {
        int j = 1 + (rand() % i);
        int t = q_order[i];
        q_order[i] = q_order[j];
        q_order[j] = t;
    }
    q_pos = 0;
}

static void set_queue_from(const stream_track *src, int cnt, int start, bool shuffle)
{
    if (!src || cnt <= 0) {
        stream_queue_clear();
        return;
    }
    if (cnt > STREAM_MAX_TRACKS)
        cnt = STREAM_MAX_TRACKS;
    memcpy(q_tracks, src, sizeof(stream_track) * (size_t)cnt);
    q_count = cnt;
    q_shuffle = shuffle;
    rebuild_order(start);
}

void stream_queue_set_from_browse(int start, bool shuffle)
{
    set_queue_from(browse_tracks, btrack_count, start, shuffle);
}

void stream_queue_set_from_search(int start, bool shuffle)
{
    set_queue_from(search_tracks, strack_count, start, shuffle);
}

void stream_queue_set_tracks(const stream_track *src, int cnt, int start, bool shuffle)
{
    set_queue_from(src, cnt, start, shuffle);
}

bool stream_queue_play_next(const stream_track *t)
{
    if (!t || !t->id[0] || q_count >= STREAM_MAX_TRACKS)
        return false;
    if (q_count == 0) {
        q_tracks[0] = *t;
        q_order[0] = 0;
        q_count = 1;
        q_pos = 0;
        return true;
    }
    int idx = q_count++;
    q_tracks[idx] = *t;
    int insert_at = q_pos + 1;
    if (insert_at < 0)
        insert_at = 0;
    if (insert_at > idx)
        insert_at = idx;
    for (int i = idx; i > insert_at; --i)
        q_order[i] = q_order[i - 1];
    q_order[insert_at] = idx;
    return true;
}

bool stream_queue_add_tail(const stream_track *t)
{
    if (!t || !t->id[0] || q_count >= STREAM_MAX_TRACKS)
        return false;
    int idx = q_count++;
    q_tracks[idx] = *t;
    q_order[idx] = idx;
    if (q_pos < 0)
        q_pos = 0;
    return true;
}

void stream_queue_clear(void)
{
    q_count = 0;
    q_pos = -1;
}

void stream_queue_set_shuffle(bool on)
{
    if (q_shuffle == on)
        return;
    int cur = (q_pos >= 0 && q_pos < q_count) ? q_order[q_pos] : 0;
    q_shuffle = on;
    rebuild_order(cur);
}

bool stream_queue_shuffle(void) { return q_shuffle; }
void stream_queue_set_repeat(int mode) { q_repeat = mode % 3; }
int stream_queue_repeat(void) { return q_repeat; }
int stream_queue_count(void) { return q_count; }
int stream_queue_at(void) { return q_pos; }

bool stream_queue_jump(int pos)
{
    if (pos < 0 || pos >= q_count)
        return false;
    q_pos = pos;
    return true;
}

const stream_track *stream_queue_current(void)
{
    return (q_pos >= 0 && q_pos < q_count) ? &q_tracks[q_order[q_pos]] : NULL;
}

const stream_track *stream_queue_track(int pos)
{
    return (pos >= 0 && pos < q_count) ? &q_tracks[q_order[pos]] : NULL;
}

int stream_queue_step(int by, bool ended)
{
    if (q_count <= 0)
        return -1;
    if (ended && q_repeat == 2) /* REPEAT_ONE */
        return q_pos >= 0 ? q_pos : 0;
    int np = q_pos + by;
    if (np >= 0 && np < q_count) {
        q_pos = np;
        return q_pos;
    }
    if (q_repeat == 1) { /* REPEAT_ALL */
        q_pos = by >= 0 ? 0 : q_count - 1;
        return q_pos;
    }
    return -1;
}

const stream_track *stream_queue_next(void)
{
    if (q_count <= 0)
        return NULL;
    if (q_repeat == 2 && q_pos >= 0)
        return &q_tracks[q_order[q_pos]];
    int np = q_pos + 1;
    if (np < q_count)
        return &q_tracks[q_order[np]];
    if (q_repeat == 1)
        return &q_tracks[q_order[0]];
    return NULL;
}

void stream_queue_update_liked(const char *id, bool liked)
{
    for (int i = 0; i < q_count; ++i)
        if (strcmp(q_tracks[i].id, id) == 0)
            q_tracks[i].liked = liked;
    for (int i = 0; i < btrack_count; ++i)
        if (strcmp(browse_tracks[i].id, id) == 0)
            browse_tracks[i].liked = liked;
    for (int i = 0; i < strack_count; ++i)
        if (strcmp(search_tracks[i].id, id) == 0)
            search_tracks[i].liked = liked;
}

bool stream_take_ui_dirty(void)
{
    bool v = ui_dirty;
    ui_dirty = false;
    return v;
}
