#include "app.h"
#include "rk_draw.h"
#include "spotify_logo.h"
#include "ytm_logo.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ---------- Dimensions & constants ---------- */
#define SCREEN_DIM      360
#define FULL_COVER_DIM  360
#define FULL_COVER_SIZE (FULL_COVER_DIM * FULL_COVER_DIM * 4)
#define MID_COVER_DIM   116
#define MID_COVER_SIZE  (MID_COVER_DIM * MID_COVER_DIM * 4)
#define THUMB_DIM       52
#define THUMB_SIZE      (THUMB_DIM * THUMB_DIM * 4)
#define DOT_DIM         44
#define DOT_SIZE        (DOT_DIM * DOT_DIM * 4)
#define THUMB_SLOTS     18

#define LYRIC_TOP       70
#define LYRIC_BOT       292
#define LYRIC_H         (LYRIC_BOT - LYRIC_TOP)
#define LYRIC_PAD_TOP   110
#define LYRIC_PAD_BOT   112
#define LYRIC_CENTER_Y  180

typedef enum {
    PG_HOME = 0,
    PG_YTM_HOME,
    PG_SD_HOME,
    PG_COLLECTIONS,
    PG_TRACKS,
    PG_PLAYER,
    PG_LYRICS,
    PG_QUEUE,
    PG_SEARCH,
    PG_ACCOUNT,
} page_id_t;

typedef enum {
    REPEAT_OFF = 0,
    REPEAT_ALL,
    REPEAT_ONE,
} repeat_mode_t;

typedef struct {
    page_id_t page;
    char kind[24];
    char browse_id[192];
    char title[128];
    char thumb_url[256];
} nav_entry_t;

/* ---------- Static pixel buffers (zero heap fragmentation) ---------- */
static uint32_t full_cover_buf[FULL_COVER_DIM * FULL_COVER_DIM];
static uint32_t dot_cover_buf[DOT_DIM * DOT_DIM];
static bool has_full_cover;
static bool has_dot_cover;
static bool has_mid_cover;
static char mid_cover_key[192];
static uint32_t mid_cover_wash = 0x1E1E1E;
static uint32_t current_wash = 0x1E1E1E;
static uint32_t current_accent = 0xE8E8E8;

typedef struct {
    char key[192];
    uint32_t pixels[THUMB_DIM * THUMB_DIM];
    rk_picture pic;
    lv_obj_t *row_img_parent;
    bool valid;
} thumb_slot_t;

static thumb_slot_t thumb_slots[THUMB_SLOTS];

/* ---------- Root screen & navigation stack ---------- */
static lv_obj_t *root_scr;
static lv_obj_t *vol_overlay;
static lv_obj_t *vol_bar;
static lv_obj_t *vol_lbl;
static uint32_t vol_hide_at;
static lv_obj_t *toast_box;
static lv_obj_t *toast_lbl;
static uint32_t toast_hide_at;
static char toast_msg[160];

static nav_entry_t nav_stack[8];
static int nav_depth = 0;

/* ---------- Data state ---------- */
static bool wifi_ok;
static bool cookie_ok;
static char cookie_detail[128] = "Memeriksa cookie...";
static bool spotify_ok;
static char spotify_detail[128] = "Taruh sp_token.json di kartu TF";
static char active_source[16] = "ytm"; /* "ytm" or "spotify" */
static char diag_ip[64] = "-";
static char diag_dns[64] = "-";
static char diag_ytm[96] = "-";
static char diag_cache[64] = "-";
static char diag_log[160] = "-";
static bool diag_loading;

static int sd_songs_cnt = -1;
static int sd_folders_cnt = -1;
static int sd_artists_cnt = -1;
static int sd_albums_cnt = -1;
static int sd_playlists_cnt = -1;
static bool sd_scanning;
static char last_sd_col_kind[24];
static char last_sd_track_kind[24];
static char last_sd_track_id[192];

static bitdisc_item col_items[BITDISC_MAX_ITEMS];
static size_t col_count;
static bool col_loading;
static char col_error[160];

static bitdisc_track list_tracks[BITDISC_MAX_TRACKS];
static size_t list_count;
static bool list_loading;
static char list_error[160];
static char list_owner_kind[24];
static char list_owner_title[128];

static bitdisc_track queue_tracks[BITDISC_MAX_TRACKS];
static size_t queue_count;
static bitdisc_track orig_queue_tracks[BITDISC_MAX_TRACKS];
static size_t orig_queue_count;
static int queue_index = -1;
static bitdisc_track current_track;
static uint32_t fetch_gen;
static bool current_liked;
static bool shuffle_on;
static repeat_mode_t repeat_mode = REPEAT_OFF;

static bitdisc_lyric lyrics[BITDISC_MAX_LYRICS];
static size_t lyric_count;
static bool lyrics_synced;
static int32_t lyric_offset_ms;
static int last_lyric_idx = -1;
static bool force_lyric_sync;
static bool lyrics_tuning;

static player_state_t last_state = PLAYER_IDLE;
static uint32_t last_shown_sec = UINT32_MAX;
static uint32_t last_shown_dur = UINT32_MAX;
static int last_bar_w = -1;
static bool bar_dragging;
static uint32_t bar_drag_ms;

/* ---------- Active page dynamic widget handles ---------- */
static rk_picture full_pic;
static rk_picture dot_pic;
static rk_picture spotify_logo_pic;
static rk_picture ytm_logo_pic;
static lv_obj_t *v_play_ico;
static lv_obj_t *v_mini_play_ico;
static lv_obj_t *v_like_ico;
static lv_obj_t *v_now_lbl;
static lv_obj_t *v_dur_lbl;
static lv_obj_t *v_bar_fill;
static lv_obj_t *v_bar_knob;
static lv_obj_t *v_lyrics_list;
static lv_obj_t *v_lyric_rows[BITDISC_MAX_LYRICS];
static lv_obj_t *v_shift_lbl;
static lv_obj_t *v_typed_lbl;
static lv_obj_t *v_kb_matrix;
static lv_obj_t *v_detail_glow;
static lv_obj_t *v_active_list;

/* Search keyboard state */
static char search_query[96];
static int kb_page;

/* Forward declarations */
static void render_page(void);
static void start_queue_index(int idx);
static void open_page(page_id_t pg, const char *kind, const char *bid, const char *title, const char *thumb_url);
static void go_back(int unused);

/* ---------- Helpers ---------- */
static nav_entry_t *cur_nav(void)
{
    return &nav_stack[nav_depth];
}

static void format_time(char *buf, size_t n, uint32_t ms)
{
    uint32_t sec = ms / 1000U;
    snprintf(buf, n, "%u:%02u", sec / 60U, sec % 60U);
}

static bool load_raw_file(const char *path, void *dst, size_t expected)
{
    if (!path || !path[0])
        return false;
    FILE *f = fopen(path, "rb");
    if (!f)
        return false;
    size_t got = fread(dst, 1, expected, f);
    fclose(f);
    return got == expected;
}

static void show_toast(const char *msg)
{
    if (!msg || !msg[0])
        return;
    snprintf(toast_msg, sizeof(toast_msg), "%s", msg);
    toast_hide_at = app_now_ms() + 2200U;
    if (!toast_box || !toast_lbl)
        return;
    rk_set_words(toast_lbl, toast_msg);
    lv_obj_clear_flag(toast_box, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(toast_box);
}

static int find_thumb_slot(const char *key)
{
    for (int i = 0; i < THUMB_SLOTS; ++i) {
        if (thumb_slots[i].valid && strcmp(thumb_slots[i].key, key) == 0)
            return i;
    }
    return -1;
}

static int find_inflight_thumb_slot(const char *key)
{
    for (int i = 0; i < THUMB_SLOTS; ++i) {
        if (thumb_slots[i].key[0] && strcmp(thumb_slots[i].key, key) == 0)
            return i;
    }
    return -1;
}

static void clear_thumb_bindings(void)
{
    for (int i = 0; i < THUMB_SLOTS; ++i) {
        thumb_slots[i].pic.obj = NULL;
        thumb_slots[i].row_img_parent = NULL;
    }
}

static void attach_thumb_to_tile(lv_obj_t *tile, const char *key, const char *vid, const char *thumb_url, bool need_mid)
{
    if (!key || !key[0])
        return;
    int slot = find_thumb_slot(key);
    if (slot >= 0) {
        if (!thumb_slots[slot].row_img_parent) {
            thumb_slots[slot].row_img_parent = tile;
            rk_picture_create(&thumb_slots[slot].pic, tile, 0, 0);
            rk_picture_set(&thumb_slots[slot].pic, thumb_slots[slot].pixels, THUMB_DIM, true);
        }
        if (need_mid && (!has_mid_cover || strcmp(mid_cover_key, key) != 0))
            backend_thumb(key, vid, thumb_url, true);
        return;
    }
    int inflight = find_inflight_thumb_slot(key);
    if (inflight >= 0)
        return;
    /* Reserve a free slot without evicting a live on-screen descriptor */
    int pick = -1;
    for (int i = 0; i < THUMB_SLOTS; ++i) {
        if (!thumb_slots[i].row_img_parent) {
            pick = i;
            break;
        }
    }
    if (pick < 0)
        return;
    thumb_slots[pick].valid = false;
    snprintf(thumb_slots[pick].key, sizeof(thumb_slots[pick].key), "%s", key);
    thumb_slots[pick].row_img_parent = tile;
    rk_picture_create(&thumb_slots[pick].pic, tile, 0, 0);
    backend_thumb(key, vid, thumb_url, need_mid);
}

/* Circular horizontal inset for fixed-height 64px list rows (never causes wrap reflow) */
static int chord_inset_at_y(int y_mid)
{
    double dy = (double)y_mid - 180.0;
    double r2 = 180.0 * 180.0 - dy * dy;
    if (r2 <= 0.0)
        return 98;
    int half = (int)sqrt(r2);
    int inset = 180 - half + 16;
    if (inset < 24)
        inset = 24;
    if (inset > 98)
        inset = 98;
    return inset;
}

static void on_list_scroll_tagged(lv_event_t *e)
{
    lv_obj_t *list = lv_event_get_target(e);
    uint32_t cnt = lv_obj_get_child_cnt(list);
    for (uint32_t i = 0; i < cnt; ++i) {
        lv_obj_t *ch = lv_obj_get_child(list, (int32_t)i);
        if (!lv_obj_has_flag(ch, LV_OBJ_FLAG_USER_1))
            continue;
        lv_area_t ca;
        lv_obj_get_coords(ch, &ca);
        int y_mid = (ca.y1 + ca.y2) / 2;
        if (y_mid < -40 || y_mid > 400)
            continue;
        int inset = chord_inset_at_y(y_mid);
        lv_obj_set_style_pad_left(ch, (lv_coord_t)inset, 0);
        lv_obj_set_style_pad_right(ch, (lv_coord_t)inset, 0);
    }
}

/* ---------- Playback queue control ---------- */
static void prefetch_neighbors(void)
{
    if (queue_count <= 1 || queue_index < 0)
        return;
    int next = (queue_index + 1) % (int)queue_count;
    if (!queue_tracks[next].cached && queue_tracks[next].id[0]) {
        backend_prefetch(queue_tracks[next].id);
        return;
    }
    int prev = (queue_index <= 0) ? ((int)queue_count - 1) : (queue_index - 1);
    if (prev != next && !queue_tracks[prev].cached && queue_tracks[prev].id[0])
        backend_prefetch(queue_tracks[prev].id);
}

static void start_queue_index(int idx)
{
    if (idx < 0 || (size_t)idx >= queue_count)
        return;
    queue_index = idx;
    current_track = queue_tracks[idx];
    current_liked = queue_tracks[idx].liked;
    has_full_cover = false;
    has_dot_cover = false;
    current_wash = rk_plain.wash;
    current_accent = rk_plain.accent;
    lyrics_tuning = false;
    bar_dragging = false;
    last_shown_sec = UINT32_MAX;
    last_shown_dur = UINT32_MAX;
    last_bar_w = -1;
    ui_on_lyric_clear(NULL);
    uint32_t my_gen = ++fetch_gen;

    if (current_track.cached && current_track.path[0]) {
        player_play_file(current_track.path, current_track.duration_sec);
        backend_cover(current_track.id);
        backend_lyrics(current_track.artist, current_track.title, current_track.duration_sec, current_track.id);
        if (strncmp(current_track.id, "sd:", 3) != 0)
            prefetch_neighbors();
    } else {
        player_stop();
        if (!backend_fetch(current_track.id, my_gen))
            show_toast("Backend tidak aktif");
    }
    if (cur_nav()->page == PG_PLAYER || cur_nav()->page == PG_LYRICS || cur_nav()->page == PG_QUEUE)
        render_page();
}

static void fisher_yates_shuffle(bitdisc_track *arr, size_t start, size_t count)
{
    if (count <= start + 1)
        return;
    srand((unsigned int)app_now_ms() ^ (unsigned int)getpid() ^ (unsigned int)rand());
    for (size_t i = count - 1; i > start; --i) {
        size_t j = start + ((size_t)rand() % (i - start + 1));
        bitdisc_track tmp = arr[i];
        arr[i] = arr[j];
        arr[j] = tmp;
    }
}

static void load_list_into_queue_and_play(int start_idx, bool do_shuffle)
{
    if (list_count == 0)
        return;
    queue_count = list_count;
    orig_queue_count = list_count;
    for (size_t i = 0; i < list_count; ++i) {
        orig_queue_tracks[i] = list_tracks[i];
        queue_tracks[i] = list_tracks[i];
    }
    shuffle_on = do_shuffle;
    if (do_shuffle && queue_count > 1) {
        fisher_yates_shuffle(queue_tracks, 0, queue_count);
        start_idx = 0;
    }
    start_queue_index(start_idx);
    open_page(PG_PLAYER, "", "", "", "");
}

/* ---------- Navigation actions ---------- */
static void open_page(page_id_t pg, const char *kind, const char *bid, const char *title, const char *thumb_url)
{
    if (nav_depth < 7) {
        nav_depth++;
    } else {
        memmove(&nav_stack[0], &nav_stack[1], sizeof(nav_entry_t) * 7);
    }
    nav_entry_t *e = &nav_stack[nav_depth];
    memset(e, 0, sizeof(*e));
    e->page = pg;
    if (kind)
        snprintf(e->kind, sizeof(e->kind), "%s", kind);
    if (bid)
        snprintf(e->browse_id, sizeof(e->browse_id), "%s", bid);
    if (title)
        snprintf(e->title, sizeof(e->title), "%s", title);
    if (thumb_url)
        snprintf(e->thumb_url, sizeof(e->thumb_url), "%s", thumb_url);
    lyrics_tuning = false;
    render_page();
}

static void go_back(int unused)
{
    (void)unused;
    if (nav_depth > 0) {
        nav_depth--;
        lyrics_tuning = false;
        nav_entry_t *nav = cur_nav();
        if (nav->page == PG_TRACKS && strcmp(nav->kind, "search") == 0 &&
            (strcmp(list_owner_kind, "search") != 0 || strcmp(list_owner_title, nav->title) != 0)) {
            list_count = 0;
            list_loading = true;
            list_error[0] = '\0';
            last_sd_track_kind[0] = '\0';
            last_sd_track_id[0] = '\0';
            snprintf(list_owner_kind, sizeof(list_owner_kind), "search");
            snprintf(list_owner_title, sizeof(list_owner_title), "%s", nav->title);
            if (!backend_search(nav->title)) {
                list_loading = false;
                snprintf(list_error, sizeof(list_error), "Backend tidak aktif");
            }
        }
        render_page();
    } else {
        app_request_exit();
    }
}

static void act_open_player(int unused)
{
    (void)unused;
    if (!current_track.id[0])
        return;
    if (cur_nav()->page != PG_PLAYER)
        open_page(PG_PLAYER, "", "", "", "");
}

static void act_toggle_play(int unused)
{
    (void)unused;
    ui_toggle_play_pause();
}

static void act_prev(int unused) { (void)unused; ui_prev_track(); }
static void act_next(int unused) { (void)unused; ui_next_track(); }

static void act_open_lyrics(int unused)
{
    (void)unused;
    open_page(PG_LYRICS, "", "", current_track.title, "");
}

static void act_open_queue(int unused)
{
    (void)unused;
    open_page(PG_QUEUE, "", "", "Antrean", "");
}

static void act_open_search(int unused)
{
    (void)unused;
    kb_page = 0;
    open_page(PG_SEARCH, "", "", "Cari", "");
}

static void act_open_account(int unused)
{
    (void)unused;
    diag_loading = true;
    backend_cookie_check();
    backend_run_diag();
    open_page(PG_ACCOUNT, "", "", "Pengaturan", "");
}

static void act_open_wifi(int unused)
{
    (void)unused;
    wifi_open(root_scr);
}

static bool is_spotify_source(void)
{
    return strcmp(active_source, "spotify") == 0;
}

static bool active_auth_ok(void)
{
    return is_spotify_source() ? spotify_ok : cookie_ok;
}

static const char *active_source_name(void)
{
    return is_spotify_source() ? "Spotify" : "YT Music";
}

static void act_toggle_source(int unused)
{
    (void)unused;
    const char *next = is_spotify_source() ? "ytm" : "spotify";
    snprintf(active_source, sizeof(active_source), "%s", next);
    backend_set_source(next);
    show_toast(is_spotify_source() ? "Sumber: Spotify" : "Sumber: YT Music");
    render_page();
}

static void act_reload_cookie(int unused)
{
    (void)unused;
    backend_cookie_check();
    show_toast("Memeriksa akun...");
}

static void act_run_diag(int unused)
{
    (void)unused;
    diag_loading = true;
    backend_run_diag();
    render_page();
}

static bool is_sp_kind(const char *k)
{
    return k && strncmp(k, "sp_", 3) == 0;
}

static bool is_yt_kind(const char *k)
{
    return k && strncmp(k, "yt_", 3) == 0;
}

static void act_home_tile(int idx)
{
    switch (idx) {
    case 0: /* Spotify -> Playlist */
        last_sd_col_kind[0] = '\0';
        col_count = 0;
        col_loading = true;
        col_error[0] = '\0';
        open_page(PG_COLLECTIONS, "sp_playlists", "", "Spotify", "");
        if (!backend_browse("sp_playlists", "")) {
            col_loading = false;
            snprintf(col_error, sizeof(col_error), "Backend tidak aktif");
            render_page();
        }
        break;
    case 1: /* YT Music -> submenu */
        open_page(PG_YTM_HOME, "ytm_home", "", "YT Music", "");
        break;
    case 5: /* Local (SD Card) */
        if (sd_songs_cnt < 0) {
            sd_scanning = true;
            if (!backend_sd_browse("stats", ""))
                sd_scanning = false;
        }
        open_page(PG_SD_HOME, "sd_home", "", "Local", "");
        break;
    case 6: /* Riwayat (YT Music) */
        last_sd_track_kind[0] = '\0';
        last_sd_track_id[0] = '\0';
        list_count = 0;
        list_loading = true;
        list_error[0] = '\0';
        has_mid_cover = false;
        mid_cover_wash = rk_plain.wash;
        open_page(PG_TRACKS, "yt_history", "FEmusic_history", "Riwayat", "");
        if (!backend_browse("yt_history", "")) {
            list_loading = false;
            snprintf(list_error, sizeof(list_error), "Backend tidak aktif");
            render_page();
        }
        break;
    default:
        break;
    }
}

static void act_ytm_category(int idx)
{
    switch (idx) {
    case 0: /* Disukai */
        last_sd_track_kind[0] = '\0';
        last_sd_track_id[0] = '\0';
        list_count = 0;
        list_loading = true;
        list_error[0] = '\0';
        has_mid_cover = false;
        mid_cover_wash = rk_plain.wash;
        open_page(PG_TRACKS, "yt_liked", "FEmusic_liked_videos", "Disukai", "");
        if (!backend_browse("yt_liked", "")) {
            list_loading = false;
            snprintf(list_error, sizeof(list_error), "Backend tidak aktif");
            render_page();
        }
        break;
    case 1: /* Playlist */
        last_sd_col_kind[0] = '\0';
        col_count = 0;
        col_loading = true;
        col_error[0] = '\0';
        open_page(PG_COLLECTIONS, "yt_playlists", "FEmusic_liked_playlists", "Playlist", "");
        if (!backend_browse("yt_playlists", "")) {
            col_loading = false;
            snprintf(col_error, sizeof(col_error), "Backend tidak aktif");
            render_page();
        }
        break;
    case 2: /* Artis */
        last_sd_col_kind[0] = '\0';
        col_count = 0;
        col_loading = true;
        col_error[0] = '\0';
        open_page(PG_COLLECTIONS, "yt_artists", "FEmusic_library_corpus_track_artists", "Artis", "");
        if (!backend_browse("yt_artists", "")) {
            col_loading = false;
            snprintf(col_error, sizeof(col_error), "Backend tidak aktif");
            render_page();
        }
        break;
    case 3: /* Album */
        last_sd_col_kind[0] = '\0';
        col_count = 0;
        col_loading = true;
        col_error[0] = '\0';
        open_page(PG_COLLECTIONS, "yt_albums", "FEmusic_liked_albums", "Album", "");
        if (!backend_browse("yt_albums", "")) {
            col_loading = false;
            snprintf(col_error, sizeof(col_error), "Backend tidak aktif");
            render_page();
        }
        break;
    case 4: /* Untukmu */
        last_sd_track_kind[0] = '\0';
        last_sd_track_id[0] = '\0';
        list_count = 0;
        list_loading = true;
        list_error[0] = '\0';
        has_mid_cover = false;
        mid_cover_wash = rk_plain.wash;
        open_page(PG_TRACKS, "yt_home", "FEmusic_home", "Untukmu", "");
        if (!backend_browse("yt_home", "")) {
            list_loading = false;
            snprintf(list_error, sizeof(list_error), "Backend tidak aktif");
            render_page();
        }
        break;
    default:
        break;
    }
}

static bool is_sd_kind(const char *k)
{
    return k && strncmp(k, "sd_", 3) == 0;
}

static void act_sd_rescan(int unused)
{
    (void)unused;
    sd_scanning = true;
    last_sd_col_kind[0] = '\0';
    last_sd_track_kind[0] = '\0';
    last_sd_track_id[0] = '\0';
    if (!backend_sd_scan()) {
        sd_scanning = false;
        show_toast("Backend tidak aktif");
        render_page();
        return;
    }
    show_toast("Memindai SD card...");
    render_page();
}

static void act_sd_category(int idx)
{
    const char *nav_kind = NULL;
    const char *api_kind = NULL;
    const char *title = NULL;
    bool is_tracks = false;
    switch (idx) {
    case 0: nav_kind = "sd_folders";   api_kind = "folders";   title = "Folder";   break;
    case 1: nav_kind = "sd_songs";     api_kind = "songs";     title = "All Song"; is_tracks = true; break;
    case 2: nav_kind = "sd_artists";   api_kind = "artists";   title = "Artist";   break;
    case 3: nav_kind = "sd_albums";    api_kind = "albums";    title = "Album";    break;
    case 4: nav_kind = "sd_playlists"; api_kind = "playlists"; title = "Playlist"; break;
    default: return;
    }

    if (is_tracks) {
        if (list_count > 0 && !list_loading &&
            strcmp(last_sd_track_kind, nav_kind) == 0 && last_sd_track_id[0] == '\0') {
            open_page(PG_TRACKS, nav_kind, "", title, "");
            return;
        }
        list_count = 0;
        list_loading = true;
        list_error[0] = '\0';
        has_mid_cover = false;
        mid_cover_wash = rk_plain.wash;
        snprintf(last_sd_track_kind, sizeof(last_sd_track_kind), "%s", nav_kind);
        last_sd_track_id[0] = '\0';
        open_page(PG_TRACKS, nav_kind, "", title, "");
        if (!backend_sd_browse(api_kind, "")) {
            list_loading = false;
            last_sd_track_kind[0] = '\0';
            snprintf(list_error, sizeof(list_error), "Backend tidak aktif");
            render_page();
        }
    } else {
        if (col_count > 0 && !col_loading && strcmp(last_sd_col_kind, nav_kind) == 0) {
            open_page(PG_COLLECTIONS, nav_kind, "", title, "");
            return;
        }
        col_count = 0;
        col_loading = true;
        col_error[0] = '\0';
        snprintf(last_sd_col_kind, sizeof(last_sd_col_kind), "%s", nav_kind);
        open_page(PG_COLLECTIONS, nav_kind, "", title, "");
        if (!backend_sd_browse(api_kind, "")) {
            col_loading = false;
            last_sd_col_kind[0] = '\0';
            snprintf(col_error, sizeof(col_error), "Backend tidak aktif");
            render_page();
        }
    }
}

static void act_tap_collection(int idx)
{
    if (idx < 0 || (size_t)idx >= col_count)
        return;
    bitdisc_item it = col_items[idx];
    const char *parent_kind = cur_nav()->kind;

    if (is_sd_kind(parent_kind)) {
        const char *sub_kind = "sd_folder";
        const char *api_kind = "folder";
        if (strcmp(parent_kind, "sd_artists") == 0) {
            sub_kind = "sd_artist";
            api_kind = "artist";
        } else if (strcmp(parent_kind, "sd_albums") == 0) {
            sub_kind = "sd_album";
            api_kind = "album";
        } else if (strcmp(parent_kind, "sd_playlists") == 0) {
            sub_kind = "sd_playlist";
            api_kind = "playlist";
        }
        if (list_count > 0 && !list_loading &&
            strcmp(last_sd_track_kind, sub_kind) == 0 &&
            strcmp(last_sd_track_id, it.browse_id) == 0) {
            open_page(PG_TRACKS, sub_kind, it.browse_id, it.title, "");
            return;
        }
        list_count = 0;
        list_loading = true;
        list_error[0] = '\0';
        has_mid_cover = false;
        mid_cover_wash = rk_plain.wash;
        snprintf(mid_cover_key, sizeof(mid_cover_key), "%s", it.browse_id);
        snprintf(last_sd_track_kind, sizeof(last_sd_track_kind), "%s", sub_kind);
        snprintf(last_sd_track_id, sizeof(last_sd_track_id), "%s", it.browse_id);
        open_page(PG_TRACKS, sub_kind, it.browse_id, it.title, "");
        if (!backend_sd_browse(api_kind, it.browse_id)) {
            list_loading = false;
            last_sd_track_kind[0] = '\0';
            last_sd_track_id[0] = '\0';
            snprintf(list_error, sizeof(list_error), "Backend tidak aktif");
            render_page();
            return;
        }
        if (it.sample_id[0])
            backend_thumb(it.browse_id, it.sample_id, "", false);
        return;
    }

    last_sd_track_kind[0] = '\0';
    last_sd_track_id[0] = '\0';
    list_count = 0;
    list_loading = true;
    list_error[0] = '\0';
    has_mid_cover = false;
    mid_cover_wash = rk_plain.wash;
    snprintf(mid_cover_key, sizeof(mid_cover_key), "%s", it.browse_id);
    open_page(PG_TRACKS, "detail", it.browse_id, it.title, it.thumb_url);
    if (!backend_browse("detail", it.browse_id)) {
        list_loading = false;
        snprintf(list_error, sizeof(list_error), "Backend tidak aktif");
        render_page();
        return;
    }
    if (it.thumb_url[0])
        backend_thumb(it.browse_id, "", it.thumb_url, true);
}

static void act_tap_track(int idx)
{
    if (idx < 0 || (size_t)idx >= list_count)
        return;
    load_list_into_queue_and_play(idx, false);
}

static void act_play_all(int shuffle_flag)
{
    if (list_count == 0)
        return;
    load_list_into_queue_and_play(0, shuffle_flag != 0);
}

static void act_tap_queue(int idx)
{
    if (idx < 0 || (size_t)idx >= queue_count)
        return;
    start_queue_index(idx);
    go_back(0);
}

static void act_toggle_like(int unused)
{
    (void)unused;
    if (!current_track.id[0])
        return;
    if (strncmp(current_track.id, "sd:", 3) == 0) {
        show_toast("Lagu lokal SD card");
        return;
    }
    bool is_sp = (strncmp(current_track.id, "sp:", 3) == 0);
    if ((is_sp && !spotify_ok) || (!is_sp && !cookie_ok)) {
        show_toast(is_sp ? "Butuh sp_token.json" : "Butuh yt_cookie.txt");
        return;
    }
    bool next_like = !current_liked;
    current_liked = next_like;
    if (v_like_ico) {
        lv_label_set_text(v_like_ico, current_liked ? IC_FAVORITE : IC_FAVORITE_BORDER);
        lv_obj_set_style_text_color(v_like_ico, rk_rgb(current_liked ? rk_plain.accent : 0xFFFFFF), 0);
    }
    backend_like(current_track.id, next_like);
}

static void act_toggle_shuffle(int unused)
{
    (void)unused;
    shuffle_on = !shuffle_on;
    if (queue_count > 1 && queue_index >= 0 && (size_t)queue_index < queue_count) {
        if (shuffle_on) {
            /* Keep current track at index 0 and Fisher-Yates shuffle the rest */
            bitdisc_track cur = queue_tracks[queue_index];
            queue_tracks[queue_index] = queue_tracks[0];
            queue_tracks[0] = cur;
            queue_index = 0;
            fisher_yates_shuffle(queue_tracks, 1, queue_count);
        } else if (orig_queue_count == queue_count) {
            /* Restore original order while keeping current track active */
            char cur_id[sizeof(current_track.id)];
            snprintf(cur_id, sizeof(cur_id), "%s", current_track.id);
            int restored_idx = 0;
            for (size_t i = 0; i < orig_queue_count; ++i) {
                queue_tracks[i] = orig_queue_tracks[i];
                if (cur_id[0] && strcmp(queue_tracks[i].id, cur_id) == 0)
                    restored_idx = (int)i;
            }
            queue_index = restored_idx;
        }
        if (strncmp(current_track.id, "sd:", 3) != 0)
            prefetch_neighbors();
    }
    show_toast(shuffle_on ? "Acak: Nyala" : "Acak: Mati");
    render_page();
}

static void act_cycle_repeat(int unused)
{
    (void)unused;
    repeat_mode = (repeat_mode_t)((repeat_mode + 1) % 3);
    show_toast(repeat_mode == REPEAT_ONE ? "Ulangi satu" : repeat_mode == REPEAT_ALL ? "Ulangi semua" : "Ulangi: Mati");
    render_page();
}

/* ---------- Seekbar interaction on PG_PLAYER ---------- */
static int calc_bar_width(uint32_t elapsed_ms, uint32_t dur_ms)
{
    if (dur_ms == 0)
        return 0;
    if (elapsed_ms >= dur_ms)
        return 228;
    return (int)(((uint64_t)elapsed_ms * 228ULL) / dur_ms);
}

static void update_seekbar_visual(uint32_t at_ms, uint32_t dur_ms)
{
    if (!v_now_lbl || !v_bar_fill || !v_bar_knob)
        return;
    char s[16];
    format_time(s, sizeof(s), at_ms);
    rk_set_words(v_now_lbl, s);
    int w = calc_bar_width(at_ms, dur_ms);
    if (w != last_bar_w) {
        last_bar_w = w;
        lv_obj_set_width(v_bar_fill, (lv_coord_t)w);
        lv_obj_set_x(v_bar_knob, (lv_coord_t)(66 + w - 6));
    }
}

static void on_seekbar_event(lv_event_t *e)
{
    uint32_t dur = 0;
    player_get_state(NULL, &dur, NULL);
    if (dur == 0 && current_track.duration_sec > 0)
        dur = (uint32_t)current_track.duration_sec * 1000U;
    if (dur == 0)
        return;
    lv_indev_t *indev = lv_indev_get_act();
    if (!indev)
        return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    int x = (int)p.x - 66;
    if (x < 0)
        x = 0;
    if (x > 228)
        x = 228;
    uint32_t ms = (uint32_t)(((uint64_t)x * dur) / 228ULL);
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED || code == LV_EVENT_PRESSING) {
        bar_dragging = true;
        bar_drag_ms = ms;
        update_seekbar_visual(ms, dur);
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        if (bar_dragging) {
            bar_dragging = false;
            player_seek_ms(bar_drag_ms);
            force_lyric_sync = true;
        }
    }
}

/* ---------- Centered flicker-free Lyrics engine ---------- */
static void style_lyric_row(int idx, int active_idx)
{
    if (idx < 0 || (size_t)idx >= lyric_count || !v_lyric_rows[idx])
        return;
    lv_obj_t *lbl = lv_obj_get_child(v_lyric_rows[idx], 0);
    if (!lbl)
        return;
    if (!lyrics_synced) {
        lv_obj_set_style_text_color(lbl, rk_rgb(0xFFFFFF), 0);
        lv_obj_set_style_text_opa(lbl, LV_OPA_COVER, 0);
    } else if (idx == active_idx) {
        lv_obj_set_style_text_color(lbl, rk_rgb(0xFFFFFF), 0);
        lv_obj_set_style_text_opa(lbl, LV_OPA_COVER, 0);
    } else if (active_idx >= 0 && (idx == active_idx - 1 || idx == active_idx + 1)) {
        lv_obj_set_style_text_color(lbl, rk_rgb(0xFFFFFF), 0);
        lv_obj_set_style_text_opa(lbl, 150, 0);
    } else {
        lv_obj_set_style_text_color(lbl, rk_rgb(0xFFFFFF), 0);
        lv_obj_set_style_text_opa(lbl, 90, 0);
    }
}

static void scroll_lyric_to_center(int idx, lv_anim_enable_t anim)
{
    if (!v_lyrics_list || idx < 0 || (size_t)idx >= lyric_count || !v_lyric_rows[idx])
        return;
    lv_obj_update_layout(v_lyrics_list);
    lv_obj_t *row = v_lyric_rows[idx];
    lv_coord_t rel_y = lv_obj_get_y(row);
    lv_coord_t row_h = lv_obj_get_height(row);
    lv_coord_t pad_top = lv_obj_get_style_pad_top(v_lyrics_list, LV_PART_MAIN);
    lv_coord_t target = LYRIC_TOP + pad_top + rel_y + row_h / 2 - LYRIC_CENTER_Y;
    if (target < 0)
        target = 0;
    lv_obj_scroll_to_y(v_lyrics_list, target, anim);
}

static void apply_active_lyric(int new_idx, lv_anim_enable_t anim)
{
    int old_idx = last_lyric_idx;
    last_lyric_idx = new_idx;
    if (cur_nav()->page != PG_LYRICS)
        return;
    for (int d = -2; d <= 2; ++d) {
        if (old_idx >= 0)
            style_lyric_row(old_idx + d, new_idx);
        if (new_idx >= 0)
            style_lyric_row(new_idx + d, new_idx);
    }
    if (new_idx == -1) {
        if (v_lyrics_list)
            lv_obj_scroll_to_y(v_lyrics_list, 0, anim);
        return;
    }
    if ((size_t)new_idx < lyric_count)
        scroll_lyric_to_center(new_idx, anim);
}

static void act_tap_lyric_line(int idx)
{
    if (idx < 0 || (size_t)idx >= lyric_count || !lyrics_synced)
        return;
    int32_t target = (int32_t)lyrics[idx].time_ms - lyric_offset_ms;
    if (target < 0)
        target = 0;
    player_seek_ms((uint32_t)target);
    force_lyric_sync = true;
}

static void act_toggle_tune(int on)
{
    lyrics_tuning = (on != 0);
    render_page();
}

static void act_nudge_lyric(int delta_half_sec)
{
    lyric_offset_ms += delta_half_sec * 500;
    force_lyric_sync = true;
    if (v_shift_lbl) {
        char buf[24];
        if (lyric_offset_ms == 0)
            snprintf(buf, sizeof(buf), "0.0s");
        else
            snprintf(buf, sizeof(buf), "%+.1fs", (double)lyric_offset_ms / 1000.0);
        rk_set_words(v_shift_lbl, buf);
    }
}

/* ---------- Unified Circular Keyboard (PG_SEARCH, matches Wi-Fi password keyboard) ---------- */
static const char *search_kb_lower[] = {
    "q", "w", "e", "r", "t", "y", "u", "i", "o", "p", "\n",
    " ", "a", "s", "d", "f", "g", "h", "j", "k", "l", " ", "\n",
    " ", "ABC", "z", "x", "c", "v", "b", "n", "m", LV_SYMBOL_BACKSPACE, " ", "\n",
    " ", "1#", "-", "_", " ", ".", " ", ""
};

static const char *search_kb_upper[] = {
    "Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P", "\n",
    " ", "A", "S", "D", "F", "G", "H", "J", "K", "L", " ", "\n",
    " ", "abc", "Z", "X", "C", "V", "B", "N", "M", LV_SYMBOL_BACKSPACE, " ", "\n",
    " ", "1#", "-", "_", " ", ".", " ", ""
};

#define KB_MODE_KEY (LV_BTNMATRIX_CTRL_CLICK_TRIG | LV_BTNMATRIX_CTRL_NO_REPEAT | 4)
#define KB_KEY_GAP(w) (LV_BTNMATRIX_CTRL_HIDDEN | (w))

static const lv_btnmatrix_ctrl_t search_kb_letter_ctrl[] = {
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    KB_KEY_GAP(1), 2, 2, 2, 2, 2, 2, 2, 2, 2, KB_KEY_GAP(1),
    KB_KEY_GAP(1), KB_MODE_KEY, 2, 2, 2, 2, 2, 2, 2, 3, KB_KEY_GAP(1),
    KB_KEY_GAP(2), KB_MODE_KEY, 2, 2, 8, 2, KB_KEY_GAP(2)
};

static const char *search_kb_sym[] = {
    "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "\n",
    "!", "@", "#", "$", "%", "^", "&", "*", "(", ")", "+", "=", "\n",
    "~", "`", "[", "]", "{", "}", "/", "\\", "|", "<", ">", "?", "\n",
    " ", "abc", ",", ":", ";", "'", "\"", " ", LV_SYMBOL_BACKSPACE, " ", ""
};

static const lv_btnmatrix_ctrl_t search_kb_sym_ctrl[] = {
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    KB_KEY_GAP(2), KB_MODE_KEY, 2, 2, 2, 2, 2, 5, 4, KB_KEY_GAP(2)
};

static void set_search_kb_mode(lv_obj_t *m, int mode)
{
    if (!m)
        return;
    kb_page = mode;
    if (mode == 1) {
        lv_btnmatrix_set_map(m, search_kb_upper);
        lv_btnmatrix_set_ctrl_map(m, search_kb_letter_ctrl);
    } else if (mode == 2) {
        lv_btnmatrix_set_map(m, search_kb_sym);
        lv_btnmatrix_set_ctrl_map(m, search_kb_sym_ctrl);
    } else {
        kb_page = 0;
        lv_btnmatrix_set_map(m, search_kb_lower);
        lv_btnmatrix_set_ctrl_map(m, search_kb_letter_ctrl);
    }
}

static void update_typed_label(void)
{
    if (!v_typed_lbl)
        return;
    char disp[104];
    snprintf(disp, sizeof(disp), "%s|", search_query);
    rk_set_words(v_typed_lbl, disp);
}

static void on_rk_kb_key(lv_event_t *e)
{
    lv_obj_t *m = lv_event_get_target(e);
    uint16_t id = lv_btnmatrix_get_selected_btn(m);
    if (id == LV_BTNMATRIX_BTN_NONE)
        return;
    const char *txt = lv_btnmatrix_get_btn_text(m, id);
    if (!txt || !txt[0])
        return;

    if (strcmp(txt, "ABC") == 0) {
        set_search_kb_mode(m, 1);
        return;
    }
    if (strcmp(txt, "abc") == 0) {
        set_search_kb_mode(m, 0);
        return;
    }
    if (strcmp(txt, "1#") == 0) {
        set_search_kb_mode(m, 2);
        return;
    }
    if (strcmp(txt, LV_SYMBOL_BACKSPACE) == 0) {
        size_t len = strlen(search_query);
        if (len > 0)
            search_query[len - 1] = '\0';
        update_typed_label();
        return;
    }
    size_t len = strlen(search_query);
    size_t add = strlen(txt);
    if (len + add < sizeof(search_query) - 1) {
        memcpy(search_query + len, txt, add + 1);
        update_typed_label();
        if (kb_page == 1)
            set_search_kb_mode(m, 0);
    }
}

static void on_rk_kb_long(lv_event_t *e)
{
    lv_obj_t *m = lv_event_get_target(e);
    uint16_t id = lv_btnmatrix_get_selected_btn(m);
    if (id == LV_BTNMATRIX_BTN_NONE)
        return;
    const char *txt = lv_btnmatrix_get_btn_text(m, id);
    if (txt && strcmp(txt, LV_SYMBOL_BACKSPACE) == 0) {
        search_query[0] = '\0';
        update_typed_label();
    }
}

static void act_kb_submit(int unused)
{
    (void)unused;
    /* Trim leading/trailing whitespace so whitespace-only searches never hang loading */
    size_t start = 0;
    while (search_query[start] == ' ' || search_query[start] == '\t')
        start++;
    size_t end = strlen(search_query);
    while (end > start && (search_query[end - 1] == ' ' || search_query[end - 1] == '\t'))
        end--;
    if (start == end)
        return;
    if (start > 0)
        memmove(search_query, search_query + start, end - start);
    search_query[end - start] = '\0';

    list_count = 0;
    list_loading = true;
    last_sd_track_kind[0] = '\0';
    last_sd_track_id[0] = '\0';
    snprintf(list_owner_kind, sizeof(list_owner_kind), "search");
    snprintf(list_owner_title, sizeof(list_owner_title), "%s", search_query);
    list_error[0] = '\0';
    has_mid_cover = false;
    mid_cover_wash = rk_plain.wash;
    open_page(PG_TRACKS, "search", "", search_query, "");
    if (!backend_search(search_query)) {
        list_loading = false;
        snprintf(list_error, sizeof(list_error), "Backend tidak aktif");
        render_page();
    }
}

/* ---------- Shared Mini-Player Pill (Rimakata daftar.png) ---------- */
static void build_mini_player(void)
{
    if (!current_track.id[0])
        return;
    rk_solid(rk_box(root_scr, 0, 311, 360, 49), 0x000000);
    lv_obj_t *pill = rk_solid(rk_button(root_scr, 74, 284, 212, 54, act_open_player, 0), rk_raised);
    lv_obj_t *ph = rk_icon(pill, IC_ALBUM, I34, rk_surface);
    lv_obj_align(ph, LV_ALIGN_LEFT_MID, 10, 0);
    rk_picture_create(&dot_pic, pill, 5, 5);
    if (has_dot_cover)
        rk_picture_set(&dot_pic, dot_cover_buf, DOT_DIM, true);

    int first_y = 28 - rk_tall(F16);
    lv_obj_t *t = rk_words(pill, 56, first_y, 102, 1, F16, 0xFFFFFF, current_track.title);
    lv_obj_t *a = rk_words(pill, 56, first_y + rk_tall(F16) - 1, 102, 1, F16, rk_plain.dim, current_track.artist);
    lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_text_align(a, LV_TEXT_ALIGN_LEFT, 0);

    player_state_t st = player_get_state(NULL, NULL, NULL);
    lv_obj_t *pb = rk_icon_button(pill, 160, 2, 50,
                                  (st == PLAYER_PLAYING || st == PLAYER_LOADING) ? IC_PAUSE : IC_PLAY_ARROW,
                                  I34, 0xFFFFFF, act_toggle_play, 0);
    v_mini_play_ico = lv_obj_get_child(pb, 0);
}

/* ---------- Screen builders ---------- */
static void build_page_home(void)
{
    lv_obj_set_style_bg_color(root_scr, rk_rgb(0x000000), 0);
    bool has_batt = (rk_status_battery(root_scr, 10) != NULL);
    int top_y = has_batt ? 26 : 12;

    rk_icon_button(root_scr, 97,  top_y, 48, IC_SEARCH,   I26, 0xFFFFFF, act_open_search, 0);
    rk_icon_button(root_scr, 156, top_y, 48, IC_WIFI,     I26,
                   wifi_ok ? 0x34D399 : rk_plain.dim, act_open_wifi, 0);
    rk_icon_button(root_scr, 215, top_y, 48, IC_SETTINGS, I26, 0xFFFFFF, act_open_account, 0);

    static const struct {
        int x, y, w, h, arg;
        const char *sym;
        const char *title;
        const char *sub;
    } cards[2] = {
        { 36, 92, 140, 76, 0, IC_GRAPHIC_EQ, "Spotify",  "Playlist" },
        {184, 92, 140, 76, 1, IC_PLAY_ARROW, "YT Music", "Library"  },
    };
    for (int i = 0; i < 2; ++i) {
        lv_obj_t *card = rk_solid(rk_button(root_scr, cards[i].x, cards[i].y, cards[i].w, cards[i].h, act_home_tile, cards[i].arg), rk_surface);
        lv_obj_set_style_radius(card, 22, 0);
        if (i == 0) {
            rk_picture_create(&spotify_logo_pic, card, 12, 20);
            rk_picture_set(&spotify_logo_pic, spotify_logo_36, SPOTIFY_LOGO_DIM, true);
        } else {
            rk_picture_create(&ytm_logo_pic, card, 12, 20);
            rk_picture_set(&ytm_logo_pic, ytm_logo_36, YTM_LOGO_DIM, true);
        }
        lv_obj_t *t = rk_words(card, 55, 19, 78, 1, F18B, 0xFFFFFF, cards[i].title);
        lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_LEFT, 0);
        lv_obj_t *s = rk_words(card, 55, 42, 78, 1, F16, rk_plain.dim, cards[i].sub);
        lv_obj_set_style_text_align(s, LV_TEXT_ALIGN_LEFT, 0);
    }

    lv_obj_t *loc = rk_solid(rk_button(root_scr, 68, 180, 224, 68, act_home_tile, 5), rk_surface);
    lv_obj_set_style_radius(loc, 22, 0);
    lv_obj_t *lbadge = rk_filled(loc, 16, 16, 36, 36, 18, rk_raised);
    rk_icon(lbadge, IC_SD_CARD, I20, rk_plain.accent);
    lv_obj_t *lt = rk_words(loc, 64, 15, 144, 1, F18B, 0xFFFFFF, "Local");
    lv_obj_set_style_text_align(lt, LV_TEXT_ALIGN_LEFT, 0);
    char lsub[32];
    if (sd_songs_cnt >= 0)
        snprintf(lsub, sizeof(lsub), "%d lagu", sd_songs_cnt);
    else
        snprintf(lsub, sizeof(lsub), "Kartu TF");
    lv_obj_t *ls = rk_words(loc, 64, 38, 144, 1, F16, rk_plain.dim, lsub);
    lv_obj_set_style_text_align(ls, LV_TEXT_ALIGN_LEFT, 0);

    build_mini_player();
}

static lv_obj_t *make_scroll_container(int y, int h, int pad_bottom)
{
    lv_obj_t *list = lv_obj_create(root_scr);
    lv_obj_remove_style_all(list);
    lv_obj_set_pos(list, 0, (lv_coord_t)y);
    lv_obj_set_size(list, 360, (lv_coord_t)h);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(list, 4, 0);
    lv_obj_set_style_pad_bottom(list, (lv_coord_t)pad_bottom, 0);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(list, on_list_scroll_tagged, LV_EVENT_SCROLL, NULL);
    v_active_list = list;
    return list;
}

static void act_retry_current(int unused)
{
    (void)unused;
    nav_entry_t *nav = cur_nav();
    if (nav->page == PG_COLLECTIONS) {
        col_count = 0;
        col_loading = true;
        col_error[0] = '\0';
        render_page();
        bool ok = false;
        if (is_sd_kind(nav->kind))
            ok = backend_sd_browse(nav->kind + 3, nav->browse_id);
        else
            ok = backend_browse(nav->kind, nav->browse_id);
        if (!ok) {
            col_loading = false;
            snprintf(col_error, sizeof(col_error), "Backend tidak aktif");
            render_page();
        }
    } else if (nav->page == PG_TRACKS) {
        list_count = 0;
        list_loading = true;
        list_error[0] = '\0';
        render_page();
        bool ok = false;
        if (strcmp(nav->kind, "search") == 0)
            ok = backend_search(nav->title);
        else if (is_sd_kind(nav->kind))
            ok = backend_sd_browse(nav->kind + 3, nav->browse_id);
        else if (strcmp(nav->kind, "offline") == 0)
            ok = backend_refresh_cache();
        else
            ok = backend_browse(nav->kind, nav->browse_id);
        if (!ok) {
            list_loading = false;
            snprintf(list_error, sizeof(list_error), "Backend tidak aktif");
            render_page();
        }
    }
}

static void build_inline_header(lv_obj_t *parent, int y, const char *title,
                                const char *right_sym, rk_action right_act)
{
    lv_obj_t *row = rk_box(parent, 0, y, 360, 44);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 4, 0);

    rk_icon_button(row, 0, 0, 38, IC_CHEVRON_LEFT, I26, 0xFFFFFF, go_back, 0);

    lv_obj_t *lbl = lv_label_create(row);
    lv_obj_set_width(lbl, LV_SIZE_CONTENT);
    lv_obj_set_style_max_width(lbl, right_act ? 136 : 168, 0);
    lv_obj_set_style_text_font(lbl, rk_font(F22X), 0);
    lv_obj_set_style_text_color(lbl, rk_rgb(0xFFFFFF), 0);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
    lv_label_set_text(lbl, title ? title : "");

    if (right_sym && right_act)
        rk_icon_button(row, 0, 0, 38, right_sym, I26, rk_plain.accent, right_act, 0);
}

static void build_empty_message(const char *title, const char *body, const char *btn_txt, rk_action btn_act)
{
    build_inline_header(root_scr, 32, title, NULL, NULL);
    lv_obj_t *msg = rk_words(root_scr, 44, 96, 272, 6, F16, rk_plain.dim, body);
    lv_obj_set_height(msg, LV_SIZE_CONTENT);
    lv_obj_set_style_max_height(msg, 114, 0);
    if (btn_txt && btn_act)
        rk_text_button(root_scr, 100, 218, 160, 46, 0xFFFFFF, 0x000000, btn_txt, btn_act, 0);
}

static void build_page_ytm_home(void)
{
    static const struct {
        const char *sym;
        const char *label;
        const char *sub;
    } cats[5] = {
        {IC_FAVORITE,    "Disukai",  "Lagu favorit"},
        {IC_QUEUE_MUSIC, "Playlist", "Koleksi playlist"},
        {IC_PERSON,      "Artis",    "Artis diikuti"},
        {IC_ALBUM,       "Album",    "Album tersimpan"},
        {IC_WHATSHOT,    "Untukmu",  "Pilihan cepat"},
    };

    lv_obj_set_style_bg_color(root_scr, rk_rgb(0x000000), 0);
    lv_obj_t *list = make_scroll_container(0, 360, current_track.id[0] ? 90 : 48);

    lv_obj_t *hdr = rk_box(list, 0, 0, 360, 92);
    build_inline_header(hdr, 24, "YT Music", NULL, NULL);
    rk_words(hdr, 60, 68, 240, 1, F16, rk_plain.dim, cookie_ok ? "YouTube Music" : "Belum terhubung");

    for (int i = 0; i < 5; ++i) {
        lv_obj_t *row = rk_button(list, 0, 0, 360, 54, act_ytm_category, i);
        lv_obj_set_style_radius(row, 0, 0);
        lv_obj_add_flag(row, LV_OBJ_FLAG_USER_1);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(row, 14, 0);
        lv_obj_set_style_pad_left(row, 44, 0);
        lv_obj_set_style_pad_right(row, 44, 0);

        lv_obj_t *ic = lv_label_create(row);
        lv_obj_set_style_text_font(ic, rk_font(I26), 0);
        lv_obj_set_style_text_color(ic, rk_rgb(rk_plain.accent), 0);
        lv_label_set_text(ic, cats[i].sym);

        lv_obj_t *col = rk_box(row, 0, 0, 190, 44);
        lv_obj_set_flex_grow(col, 1);
        lv_obj_t *t = rk_words(col, 0, 1, 190, 1, F18B, 0xFFFFFF, cats[i].label);
        lv_obj_set_width(t, lv_pct(100));
        lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_LEFT, 0);
        lv_obj_t *s = rk_words(col, 0, 23, 190, 1, F16, rk_plain.dim, cats[i].sub);
        lv_obj_set_width(s, lv_pct(100));
        lv_obj_set_style_text_align(s, LV_TEXT_ALIGN_LEFT, 0);
    }

    lv_obj_update_layout(list);
    lv_event_send(list, LV_EVENT_SCROLL, NULL);
    build_mini_player();
}

static void build_page_sd_home(void)
{
    static const struct {
        const char *sym;
        const char *label;
    } cats[5] = {
        {IC_FOLDER,      "Folder"},
        {IC_MUSIC_NOTE,  "All Song"},
        {IC_PERSON,      "Artist"},
        {IC_ALBUM,       "Album"},
        {IC_QUEUE_MUSIC, "Playlist"},
    };
    int counts[5] = {sd_folders_cnt, sd_songs_cnt, sd_artists_cnt, sd_albums_cnt, sd_playlists_cnt};

    lv_obj_set_style_bg_color(root_scr, rk_rgb(0x000000), 0);
    lv_obj_t *list = make_scroll_container(0, 360, current_track.id[0] ? 90 : 48);

    lv_obj_t *hdr = rk_box(list, 0, 0, 360, 92);
    build_inline_header(hdr, 24, "Local", IC_REFRESH, act_sd_rescan);
    char stbuf[48];
    if (sd_scanning)
        snprintf(stbuf, sizeof(stbuf), "Memindai SD card...");
    else if (sd_songs_cnt >= 0)
        snprintf(stbuf, sizeof(stbuf), "%d lagu tersimpan", sd_songs_cnt);
    else
        snprintf(stbuf, sizeof(stbuf), "Kartu TF lokal");
    rk_words(hdr, 60, 68, 240, 1, F16, rk_plain.dim, stbuf);

    for (int i = 0; i < 5; ++i) {
        lv_obj_t *row = rk_button(list, 0, 0, 360, 54, act_sd_category, i);
        lv_obj_set_style_radius(row, 0, 0);
        lv_obj_add_flag(row, LV_OBJ_FLAG_USER_1);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(row, 14, 0);
        lv_obj_set_style_pad_left(row, 44, 0);
        lv_obj_set_style_pad_right(row, 44, 0);

        lv_obj_t *ic = lv_label_create(row);
        lv_obj_set_style_text_font(ic, rk_font(I26), 0);
        lv_obj_set_style_text_color(ic, rk_rgb(rk_plain.accent), 0);
        lv_label_set_text(ic, cats[i].sym);

        lv_obj_t *col = rk_box(row, 0, 0, 190, 44);
        lv_obj_set_flex_grow(col, 1);
        lv_obj_t *t = rk_words(col, 0, 1, 190, 1, F18B, 0xFFFFFF, cats[i].label);
        lv_obj_set_width(t, lv_pct(100));
        lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_LEFT, 0);
        char cbuf[32];
        if (counts[i] >= 0)
            snprintf(cbuf, sizeof(cbuf), "%d item", counts[i]);
        else
            snprintf(cbuf, sizeof(cbuf), "-");
        lv_obj_t *s = rk_words(col, 0, 23, 190, 1, F16, rk_plain.dim, cbuf);
        lv_obj_set_width(s, lv_pct(100));
        lv_obj_set_style_text_align(s, LV_TEXT_ALIGN_LEFT, 0);
    }

    lv_obj_update_layout(list);
    lv_event_send(list, LV_EVENT_SCROLL, NULL);
    build_mini_player();
}

static void build_page_collections(void)
{
    nav_entry_t *nav = cur_nav();
    lv_obj_set_style_bg_color(root_scr, rk_rgb(0x000000), 0);

    if (col_loading) {
        build_inline_header(root_scr, 32, nav->title, NULL, NULL);
        char lmsg[48];
        if (is_sd_kind(nav->kind))
            snprintf(lmsg, sizeof(lmsg), "Membaca SD card...");
        else if (is_sp_kind(nav->kind))
            snprintf(lmsg, sizeof(lmsg), "Memuat dari Spotify...");
        else if (is_yt_kind(nav->kind))
            snprintf(lmsg, sizeof(lmsg), "Memuat dari YT Music...");
        else
            snprintf(lmsg, sizeof(lmsg), "Memuat dari %s...", active_source_name());
        rk_words(root_scr, 60, 164, 240, 1, F18, rk_plain.dim, lmsg);
        build_mini_player();
        return;
    }
    if (col_error[0] || col_count == 0) {
        bool auth_ok = is_sp_kind(nav->kind) ? spotify_ok : (is_yt_kind(nav->kind) ? cookie_ok : active_auth_ok());
        bool need_auth = (!is_sd_kind(nav->kind) && !auth_ok);
        build_empty_message(nav->title,
                            col_error[0] ? col_error : (is_sd_kind(nav->kind) ? "Tidak ada item di SD card" : "Belum ada item di akun"),
                            need_auth ? "Pengaturan" : (col_error[0] ? "Coba lagi" : NULL),
                            need_auth ? act_open_account : (col_error[0] ? act_retry_current : NULL));
        build_mini_player();
        return;
    }

    lv_obj_t *list = make_scroll_container(0, 360, current_track.id[0] ? 90 : 48);

    /* Scrollable header */
    lv_obj_t *hdr = rk_box(list, 0, 0, 360, 92);
    build_inline_header(hdr, 24, nav->title, NULL, NULL);
    char cntbuf[32];
    snprintf(cntbuf, sizeof(cntbuf), "%u item", (unsigned)col_count);
    rk_words(hdr, 60, 68, 240, 1, F16, rk_plain.dim, cntbuf);

    const char *ph_sym = (strcmp(nav->kind, "sd_folders") == 0) ? IC_FOLDER :
                         (strcmp(nav->kind, "albums") == 0 || strcmp(nav->kind, "yt_albums") == 0 || strcmp(nav->kind, "sd_albums") == 0) ? IC_ALBUM :
                         (strcmp(nav->kind, "artists") == 0 || strcmp(nav->kind, "yt_artists") == 0 || strcmp(nav->kind, "sd_artists") == 0) ? IC_PERSON : IC_QUEUE_MUSIC;

    for (size_t i = 0; i < col_count; ++i) {
        lv_obj_t *row = rk_button(list, 0, 0, 360, 64, act_tap_collection, (int)i);
        lv_obj_set_style_radius(row, 0, 0);
        lv_obj_add_flag(row, LV_OBJ_FLAG_USER_1);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(row, 12, 0);
        lv_obj_set_style_pad_left(row, 34, 0);
        lv_obj_set_style_pad_right(row, 34, 0);

        lv_obj_t *tile = rk_filled(row, 0, 0, THUMB_DIM, THUMB_DIM, 8, rk_surface);
        rk_icon(tile, ph_sym, I26, rk_plain.accent);
        if (i < THUMB_SLOTS) {
            if (col_items[i].sample_id[0])
                attach_thumb_to_tile(tile, col_items[i].browse_id, col_items[i].sample_id, "", false);
            else if (col_items[i].thumb_url[0])
                attach_thumb_to_tile(tile, col_items[i].browse_id, "", col_items[i].thumb_url, false);
        }

        lv_obj_t *col = rk_box(row, 0, 0, 180, 48);
        lv_obj_set_flex_grow(col, 1);
        lv_obj_t *t = rk_words(col, 0, 2, 180, 1, F18B, 0xFFFFFF, col_items[i].title);
        lv_obj_set_width(t, lv_pct(100));
        lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_LEFT, 0);
        lv_obj_t *s = rk_words(col, 0, 25, 180, 1, F16, rk_plain.dim,
                               col_items[i].subtitle[0] ? col_items[i].subtitle : nav->title);
        lv_obj_set_width(s, lv_pct(100));
        lv_obj_set_style_text_align(s, LV_TEXT_ALIGN_LEFT, 0);
    }

    lv_obj_update_layout(list);
    lv_event_send(list, LV_EVENT_SCROLL, NULL);
    build_mini_player();
}

static void add_rimakata_track_row(lv_obj_t *list, const bitdisc_track *tr, int idx, rk_action on_tap, bool load_thumb)
{
    bool is_playing = (current_track.id[0] && strcmp(current_track.id, tr->id) == 0);
    lv_obj_t *row = rk_button(list, 0, 0, 360, 64, on_tap, idx);
    lv_obj_set_style_radius(row, 0, 0);
    lv_obj_add_flag(row, LV_OBJ_FLAG_USER_1);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 11, 0);
    lv_obj_set_style_pad_left(row, 34, 0);
    lv_obj_set_style_pad_right(row, 34, 0);

    lv_obj_t *tile = rk_filled(row, 0, 0, THUMB_DIM, THUMB_DIM, 8, rk_surface);
    rk_icon(tile, is_playing ? IC_GRAPHIC_EQ : IC_MUSIC_NOTE, I26,
            is_playing ? rk_plain.accent : rk_plain.dim);
    if (load_thumb && idx < THUMB_SLOTS)
        attach_thumb_to_tile(tile, tr->id, tr->id, tr->thumb_url, false);

    lv_obj_t *col = rk_box(row, 0, 0, 172, 48);
    lv_obj_set_flex_grow(col, 1);
    lv_obj_t *t = rk_words(col, 0, 2, 172, 1, F18B, is_playing ? rk_plain.accent : 0xFFFFFF, tr->title);
    lv_obj_set_width(t, lv_pct(100));
    lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_LEFT, 0);

    char sub[128];
    if (tr->duration_sec > 0)
        snprintf(sub, sizeof(sub), "%s • %d:%02d", tr->artist, tr->duration_sec / 60, tr->duration_sec % 60);
    else
        snprintf(sub, sizeof(sub), "%s", tr->artist);
    lv_obj_t *s = rk_words(col, 0, 25, 172, 1, F16, rk_plain.dim, sub);
    lv_obj_set_width(s, lv_pct(100));
    lv_obj_set_style_text_align(s, LV_TEXT_ALIGN_LEFT, 0);

    if (is_playing) {
        lv_obj_t *eq = lv_label_create(row);
        lv_obj_set_style_text_font(eq, rk_font(I20), 0);
        lv_obj_set_style_text_color(eq, rk_rgb(rk_plain.accent), 0);
        lv_label_set_text(eq, IC_GRAPHIC_EQ);
    }
}

static void build_page_tracks(void)
{
    nav_entry_t *nav = cur_nav();
    lv_obj_set_style_bg_color(root_scr, rk_rgb(0x000000), 0);

    if (list_loading) {
        build_inline_header(root_scr, 32, nav->title, NULL, NULL);
        char lmsg[48];
        if (is_sd_kind(nav->kind))
            snprintf(lmsg, sizeof(lmsg), "Membaca SD card...");
        else
            snprintf(lmsg, sizeof(lmsg), strcmp(nav->kind, "search") == 0 ? "Mencari di %s..." : "Memuat lagu...", active_source_name());
        rk_words(root_scr, 60, 164, 240, 1, F18, rk_plain.dim, lmsg);
        build_mini_player();
        return;
    }
    if (list_error[0] || list_count == 0) {
        bool auth_ok = is_sp_kind(nav->kind) ? spotify_ok : (is_yt_kind(nav->kind) ? cookie_ok : active_auth_ok());
        bool need_auth = (!is_sd_kind(nav->kind) && !auth_ok && strcmp(nav->kind, "search") != 0 && strcmp(nav->kind, "offline") != 0);
        build_empty_message(nav->title,
                            list_error[0] ? list_error : "Tidak ada lagu",
                            need_auth ? "Pengaturan" : (list_error[0] ? "Coba lagi" : NULL),
                            need_auth ? act_open_account : (list_error[0] ? act_retry_current : NULL));
        build_mini_player();
        return;
    }

    lv_obj_t *list = make_scroll_container(0, 360, current_track.id[0] ? 90 : 48);

    bool is_search = (strcmp(nav->kind, "search") == 0);
    int hdr_h = is_search ? 148 : 154;
    lv_obj_t *hdr = rk_box(list, 0, 0, 360, hdr_h);
    int row_thumb_limit = THUMB_SLOTS;

    if (!is_search) {
        /* Compact Rimakata monochrome header with official inline '< Title' */
        v_detail_glow = rk_solid(rk_box(hdr, 0, 0, 360, hdr_h), mid_cover_wash);
        lv_obj_set_style_bg_grad_color(v_detail_glow, rk_rgb(0x000000), 0);
        lv_obj_set_style_bg_grad_dir(v_detail_glow, LV_GRAD_DIR_VER, 0);

        build_inline_header(hdr, 28, nav->title, NULL, NULL);

        /* Compact 52x52 cover/icon tile beside count + Shuffle/Play */
        lv_obj_t *tile = rk_filled(hdr, 74, 78, THUMB_DIM, THUMB_DIM, 10, rk_surface);
        const char *ic = (strcmp(nav->kind, "liked") == 0 || strcmp(nav->kind, "yt_liked") == 0) ? IC_FAVORITE :
                         (strcmp(nav->kind, "offline") == 0 || strcmp(nav->kind, "sd_songs") == 0) ? IC_SD_CARD :
                         (strcmp(nav->kind, "sd_folder") == 0) ? IC_FOLDER :
                         (strcmp(nav->kind, "sd_artist") == 0) ? IC_PERSON :
                         (strcmp(nav->kind, "sd_album") == 0) ? IC_ALBUM :
                         (strcmp(nav->kind, "history") == 0 || strcmp(nav->kind, "yt_history") == 0) ? IC_HISTORY :
                         (strcmp(nav->kind, "home") == 0 || strcmp(nav->kind, "yt_home") == 0) ? IC_WHATSHOT : IC_QUEUE_MUSIC;
        rk_icon(tile, ic, I26, rk_plain.accent);
        const char *hdr_key = nav->browse_id[0] ? nav->browse_id : (list_count > 0 ? list_tracks[0].id : "");
        const char *hdr_vid = is_sd_kind(nav->kind) && list_count > 0 ? list_tracks[0].id :
                              (nav->thumb_url[0] ? "" : (list_count > 0 ? list_tracks[0].id : ""));
        const char *hdr_url = nav->thumb_url[0] ? nav->thumb_url : (list_count > 0 ? list_tracks[0].thumb_url : "");
        if (hdr_key[0] && (hdr_vid[0] || hdr_url[0])) {
            attach_thumb_to_tile(tile, hdr_key, hdr_vid, hdr_url, false);
            row_thumb_limit = THUMB_SLOTS - 1;
        }

        char sub[48];
        snprintf(sub, sizeof(sub), "%u lagu", (unsigned)list_count);
        lv_obj_t *sub_lbl = rk_words(hdr, 138, 76, 160, 1, F16, rk_plain.dim, sub);
        lv_obj_set_style_text_align(sub_lbl, LV_TEXT_ALIGN_LEFT, 0);

        rk_solid(rk_icon_button(hdr, 138, 98, 40, IC_SHUFFLE, I20, 0xFFFFFF, act_play_all, 1), rk_raised);
        rk_solid(rk_icon_button(hdr, 188, 96, 44, IC_PLAY_ARROW, I26, 0x000000, act_play_all, 0), rk_plain.accent);
    } else {
        build_inline_header(hdr, 28, nav->title, NULL, NULL);
        char sub[48];
        snprintf(sub, sizeof(sub), "%u lagu", (unsigned)list_count);
        rk_words(hdr, 52, 72, 256, 1, F16, rk_plain.dim, sub);
        rk_solid(rk_icon_button(hdr, 102, 98, 42, IC_SHUFFLE, I20, 0xFFFFFF, act_play_all, 1), rk_raised);
        rk_solid(rk_icon_button(hdr, 155, 94, 48, IC_PLAY_ARROW, I26, 0x000000, act_play_all, 0), rk_plain.accent);
        rk_solid(rk_icon_button(hdr, 214, 98, 42, IC_SEARCH, I20, 0xFFFFFF, act_open_search, 0), rk_raised);
    }

    for (size_t i = 0; i < list_count; ++i)
        add_rimakata_track_row(list, &list_tracks[i], (int)i, act_tap_track, (int)i < row_thumb_limit);

    lv_obj_update_layout(list);
    lv_event_send(list, LV_EVENT_SCROLL, NULL);
    build_mini_player();
}

static void build_page_player(void)
{
    lv_obj_set_style_bg_color(root_scr, rk_rgb(0x0A0608), 0);

    /* Full-bleed 360x360 cover art faded into dark ground (Rimakata layar.png middle) */
    rk_picture_create(&full_pic, root_scr, 0, 0);
    if (has_full_cover)
        rk_picture_set(&full_pic, full_cover_buf, FULL_COVER_DIM, false);

    bool has_batt = (rk_status_battery(root_scr, 11) != NULL);
    rk_icon_button(root_scr, 150, has_batt ? 26 : 10, 60, IC_EXPAND_MORE, I34, 0xFFFFFF, go_back, 0);

    /* Title & artist */
    lv_obj_t *tl = rk_words(root_scr, 58, 129, 244, 1, F25X, 0xFFFFFF,
                            current_track.title[0] ? current_track.title : "BitDisc");
    lv_label_set_long_mode(tl, LV_LABEL_LONG_SCROLL_CIRCULAR);
    rk_words(root_scr, 68, 161, 224, 1, F18, 0xCCCCCC,
             current_track.artist[0] ? current_track.artist : "YouTube Music");

    /* Live YT Music Like heart button on right (Rimakata layar.png) */
    lv_obj_t *lb = rk_icon_button(root_scr, 304, 134, 46,
                                  current_liked ? IC_FAVORITE : IC_FAVORITE_BORDER,
                                  I26, current_liked ? rk_plain.accent : 0xFFFFFF,
                                  act_toggle_like, 0);
    v_like_ico = lv_obj_get_child(lb, 0);

    /* Interactive seekbar */
    rk_filled(root_scr, 66, 200, 228, 5, 2, 0x555555);
    v_bar_fill = rk_filled(root_scr, 66, 200, 0, 5, 2, 0xFFFFFF);
    v_bar_knob = rk_filled(root_scr, 60, 196, 13, 13, 7, 0xFFFFFF);

    uint32_t elapsed = 0, dur = 0;
    player_state_t st = player_get_state(&elapsed, &dur, NULL);
    if (dur == 0 && current_track.duration_sec > 0)
        dur = (uint32_t)current_track.duration_sec * 1000U;

    v_now_lbl = rk_words(root_scr, 42, 210, 70, 1, F16, 0xCCCCCC, "0:00");
    char dbuf[16] = "";
    if (dur > 0)
        format_time(dbuf, sizeof(dbuf), dur);
    v_dur_lbl = rk_words(root_scr, 248, 210, 70, 1, F16, 0xCCCCCC, dbuf);
    last_shown_dur = dur;
    last_bar_w = -1;
    update_seekbar_visual(elapsed, dur);

    lv_obj_t *touch = rk_box(root_scr, 52, 184, 256, 48);
    lv_obj_add_flag(touch, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(touch, on_seekbar_event, LV_EVENT_ALL, NULL);

    /* Controls row */
    rk_icon_button(root_scr, 38, 245, 42, IC_SHUFFLE, I26,
                   shuffle_on ? rk_plain.accent : 0x8A8A8A, act_toggle_shuffle, 0);
    rk_icon_button(root_scr, 84, 238, 56, IC_SKIP_PREVIOUS, I44, 0xFFFFFF, act_prev, 0);
    lv_obj_t *pb = rk_solid(rk_icon_button(root_scr, 148, 234, 64,
                                           (st == PLAYER_PLAYING || st == PLAYER_LOADING) ? IC_PAUSE : IC_PLAY_ARROW,
                                           I44, 0x000000, act_toggle_play, 0), 0xFFFFFF);
    v_play_ico = lv_obj_get_child(pb, 0);
    rk_icon_button(root_scr, 220, 238, 56, IC_SKIP_NEXT, I44, 0xFFFFFF, act_next, 0);
    rk_icon_button(root_scr, 280, 245, 42,
                   repeat_mode == REPEAT_ONE ? IC_REPEAT_ONE : IC_REPEAT,
                   I26, repeat_mode != REPEAT_OFF ? rk_plain.accent : 0x8A8A8A,
                   act_cycle_repeat, 0);

    /* Bottom Lyrics & Queue buttons */
    rk_icon_button(root_scr, 116, 306, 48, IC_LYRICS, I26, 0xFFFFFF, act_open_lyrics, 0);
    rk_icon_button(root_scr, 196, 306, 48, IC_QUEUE_MUSIC, I26, 0xFFFFFF, act_open_queue, 0);
}

static void build_page_lyrics(void)
{
    uint32_t bg = current_wash ? current_wash : rk_plain.wash;
    lv_obj_set_style_bg_color(root_scr, rk_rgb(bg), 0);

    /* Scrollable flicker-free lyrics sheet (NO width mutation on scroll!) */
    if (lyric_count > 0) {
        v_lyrics_list = lv_obj_create(root_scr);
        lv_obj_remove_style_all(v_lyrics_list);
        lv_obj_set_pos(v_lyrics_list, 0, LYRIC_TOP);
        lv_obj_set_size(v_lyrics_list, 360, LYRIC_H);
        lv_obj_set_flex_flow(v_lyrics_list, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(v_lyrics_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_row(v_lyrics_list, 14, 0);
        lv_obj_set_style_pad_top(v_lyrics_list, lyrics_synced ? LYRIC_PAD_TOP : 16, 0);
        lv_obj_set_style_pad_bottom(v_lyrics_list, lyrics_synced ? LYRIC_PAD_BOT : 40, 0);
        lv_obj_set_scroll_dir(v_lyrics_list, LV_DIR_VER);
        lv_obj_set_scrollbar_mode(v_lyrics_list, LV_SCROLLBAR_MODE_OFF);

        for (size_t i = 0; i < lyric_count; ++i) {
            lv_obj_t *row = rk_button(v_lyrics_list, 0, 0, 272, LV_SIZE_CONTENT, act_tap_lyric_line, (int)i);
            lv_obj_set_height(row, LV_SIZE_CONTENT);
            lv_obj_set_style_radius(row, 10, 0);
            lv_obj_set_style_pad_ver(row, 4, 0);

            lv_obj_t *lbl = lv_label_create(row);
            lv_obj_set_width(lbl, 272);
            lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
            lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_set_style_text_font(lbl, rk_font(F21X), 0);
            lv_label_set_text(lbl, lyrics[i].text);
            v_lyric_rows[i] = row;
            style_lyric_row((int)i, last_lyric_idx);
        }
        if (lyrics_synced)
            scroll_lyric_to_center(last_lyric_idx >= 0 ? last_lyric_idx : 0, LV_ANIM_OFF);
    } else {
        rk_words(root_scr, 50, 156, 260, 2, F21X, 0xFFFFFF, "Belum ada lirik");
        rk_words(root_scr, 50, 190, 260, 2, F16, 0xE6DFE2, "Lirik diambil otomatis dari LRCLIB");
    }

    /* Top cap bar */
    rk_solid(rk_box(root_scr, 0, 0, 360, LYRIC_TOP), bg);
    rk_icon_button(root_scr, 150, 0, 56, IC_EXPAND_MORE, I34, 0xFFFFFF, go_back, 0);
    rk_words(root_scr, 80, 44, 200, 1, F16, 0xE6DFE2,
             current_track.title[0] ? current_track.title : "Lirik");

    /* Bottom bar (normal vs sync tuner — identical to Rimakata show_lyrics) */
    int bot_y = lyrics_tuning ? 256 : LYRIC_BOT;
    rk_solid(rk_box(root_scr, 0, bot_y, 360, 360 - bot_y), bg);
    if (lyrics_tuning) {
        char s[24];
        if (lyric_offset_ms == 0)
            snprintf(s, sizeof(s), "0.0s");
        else
            snprintf(s, sizeof(s), "%+.1fs", (double)lyric_offset_ms / 1000.0);
        rk_solid(rk_icon_button(root_scr, 62, 260, 54, IC_REMOVE, I34, 0x000000, act_nudge_lyric, -1), 0xFFFFFF);
        rk_solid(rk_icon_button(root_scr, 244, 260, 54, IC_ADD, I34, 0x000000, act_nudge_lyric, 1), 0xFFFFFF);
        v_shift_lbl = rk_words(root_scr, 116, 272, 128, 1, F25X, 0xFFFFFF, s);
        rk_icon_button(root_scr, 155, 308, 50, IC_CHECK, I34, 0xFFFFFF, act_toggle_tune, 0);
    } else {
        if (lyrics_synced)
            rk_icon_button(root_scr, 96, 298, 50, IC_TUNE, I26, 0xFFFFFF, act_toggle_tune, 1);
        player_state_t st = player_get_state(NULL, NULL, NULL);
        lv_obj_t *pb = rk_solid(rk_icon_button(root_scr, 153, 297, 54,
                                               (st == PLAYER_PLAYING || st == PLAYER_LOADING) ? IC_PAUSE : IC_PLAY_ARROW,
                                               I34, 0x000000, act_toggle_play, 0), 0xFFFFFF);
        v_play_ico = lv_obj_get_child(pb, 0);
        rk_icon_button(root_scr, 214, 298, 50, IC_QUEUE_MUSIC, I26, 0xFFFFFF, act_open_queue, 0);
    }
}

static void build_page_queue(void)
{
    lv_obj_set_style_bg_color(root_scr, rk_rgb(0x000000), 0);
    if (queue_count == 0) {
        build_empty_message("Antrean", "Belum ada lagu di antrean", NULL, NULL);
        return;
    }
    lv_obj_t *list = make_scroll_container(0, 360, 48);

    lv_obj_t *hdr = rk_box(list, 0, 0, 360, 92);
    build_inline_header(hdr, 24, "Antrean", NULL, NULL);
    char sub[32];
    snprintf(sub, sizeof(sub), "%u lagu", (unsigned)queue_count);
    rk_words(hdr, 60, 68, 240, 1, F16, rk_plain.dim, sub);

    for (size_t i = 0; i < queue_count; ++i)
        add_rimakata_track_row(list, &queue_tracks[i], (int)i, act_tap_queue, false);

    lv_obj_update_layout(list);
    lv_event_send(list, LV_EVENT_SCROLL, NULL);
}

static void build_page_search(void)
{
    lv_obj_set_style_bg_color(root_scr, rk_rgb(0x000000), 0);
    char shdr[40];
    snprintf(shdr, sizeof(shdr), "Cari di %s", active_source_name());
    rk_words(root_scr, 80, 22, 200, 1, F16, rk_plain.dim, shdr);

    v_typed_lbl = rk_words(root_scr, 64, 50, 232, 1, F21X, 0xFFFFFF, "");
    lv_label_set_long_mode(v_typed_lbl, LV_LABEL_LONG_CLIP);
    update_typed_label();

    v_kb_matrix = lv_btnmatrix_create(root_scr);
    lv_obj_remove_style_all(v_kb_matrix);
    lv_obj_clear_flag(v_kb_matrix, LV_OBJ_FLAG_CLICK_FOCUSABLE);
    lv_obj_set_style_base_dir(v_kb_matrix, LV_BASE_DIR_LTR, 0);
    lv_obj_set_pos(v_kb_matrix, 28, 96);
    lv_obj_set_size(v_kb_matrix, 304, 166);
    lv_obj_set_style_pad_gap(v_kb_matrix, 3, LV_PART_MAIN);
    lv_obj_set_style_text_font(v_kb_matrix, &lv_font_montserrat_20, LV_PART_ITEMS);
    lv_obj_set_style_text_color(v_kb_matrix, rk_rgb(0xFFFFFF), LV_PART_ITEMS);
    lv_obj_set_style_radius(v_kb_matrix, 10, LV_PART_ITEMS);
    lv_obj_set_style_bg_color(v_kb_matrix, rk_rgb(0xFFFFFF), LV_PART_ITEMS);
    lv_obj_set_style_bg_opa(v_kb_matrix, 26, LV_PART_ITEMS);
    lv_obj_set_style_bg_color(v_kb_matrix, rk_rgb(rk_plain.accent), LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_text_color(v_kb_matrix, lv_color_black(), LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(v_kb_matrix, LV_OPA_COVER, LV_PART_ITEMS | LV_STATE_PRESSED);
    set_search_kb_mode(v_kb_matrix, kb_page);
    lv_obj_add_event_cb(v_kb_matrix, on_rk_kb_key, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(v_kb_matrix, on_rk_kb_long, LV_EVENT_LONG_PRESSED, NULL);

    rk_text_button(root_scr, 114, 270, 132, 42, rk_plain.accent, 0x000000, "Cari", act_kb_submit, 0);
    rk_icon_button(root_scr, 157, 314, 46, IC_CLOSE, I26, rk_plain.dim, go_back, 0);
}

static void add_account_row(lv_obj_t *list, const char *sym, uint32_t sym_col,
                            const char *title, const char *sub, rk_action act)
{
    lv_obj_t *row = rk_button(list, 0, 0, 360, 62, act, 0);
    lv_obj_set_style_radius(row, 0, 0);
    lv_obj_add_flag(row, LV_OBJ_FLAG_USER_1);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 14, 0);
    lv_obj_set_style_pad_left(row, 38, 0);
    lv_obj_set_style_pad_right(row, 38, 0);

    lv_obj_t *ic = lv_label_create(row);
    lv_obj_set_style_text_font(ic, rk_font(I26), 0);
    lv_obj_set_style_text_color(ic, rk_rgb(sym_col), 0);
    lv_label_set_text(ic, sym);

    lv_obj_t *col = rk_box(row, 0, 0, 210, 46);
    lv_obj_set_flex_grow(col, 1);
    lv_obj_t *t = rk_words(col, 0, 2, 210, 1, F18B, 0xFFFFFF, title);
    lv_obj_set_width(t, lv_pct(100));
    lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_t *s = rk_words(col, 0, 25, 210, 1, F16, rk_plain.dim, sub);
    lv_obj_set_width(s, lv_pct(100));
    lv_obj_set_style_text_align(s, LV_TEXT_ALIGN_LEFT, 0);
}

static void build_page_account(void)
{
    lv_obj_set_style_bg_color(root_scr, rk_rgb(0x000000), 0);
    lv_obj_t *list = make_scroll_container(0, 360, 48);

    lv_obj_t *hdr = rk_box(list, 0, 0, 360, 84);
    build_inline_header(hdr, 24, "Pengaturan", NULL, NULL);

    add_account_row(list, IC_SWAP_VERT, rk_plain.accent,
                    "Sumber Musik", is_spotify_source() ? "Spotify (ketuk untuk ganti)" : "YouTube Music (ketuk untuk ganti)",
                    act_toggle_source);
    add_account_row(list, IC_PERSON, cookie_ok ? 0x34D399 : rk_plain.dim,
                    "Cookie YT Music", cookie_detail, act_reload_cookie);
    add_account_row(list, IC_MUSIC_NOTE, spotify_ok ? 0x34D399 : rk_plain.dim,
                    "Akun Spotify", spotify_detail, act_reload_cookie);
    add_account_row(list, IC_REFRESH, rk_plain.accent,
                    "YouTube Music", diag_loading ? "Menguji koneksi..." : diag_ytm, act_run_diag);
    add_account_row(list, IC_SD_CARD, rk_plain.dim,
                    "Cache Local", diag_cache, act_run_diag);
    add_account_row(list, IC_INFO, rk_plain.dim,
                    "Log Terakhir", diag_log, act_run_diag);

    lv_obj_update_layout(list);
    lv_event_send(list, LV_EVENT_SCROLL, NULL);
}

/* ---------- Overlay HUDs (Volume & Toast) ---------- */
static void rebuild_overlays(void)
{
    unsigned int vol = player_get_volume();
    char vbuf[24];
    snprintf(vbuf, sizeof(vbuf), "Vol %u%%", vol);
    vol_overlay = rk_filled(root_scr, 82, 144, 196, 72, 20, rk_surface);
    lv_obj_set_style_bg_opa(vol_overlay, LV_OPA_90, 0);
    lv_obj_set_style_border_color(vol_overlay, rk_rgb(rk_plain.accent), 0);
    lv_obj_set_style_border_width(vol_overlay, 2, 0);
    vol_lbl = rk_words(vol_overlay, 0, 8, 196, 1, F21X, 0xFFFFFF, vbuf);
    vol_bar = lv_bar_create(vol_overlay);
    lv_obj_set_size(vol_bar, 152, 10);
    lv_bar_set_range(vol_bar, 0, 100);
    lv_bar_set_value(vol_bar, (int32_t)vol, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(vol_bar, rk_rgb(rk_raised), LV_PART_MAIN);
    lv_obj_set_style_bg_color(vol_bar, rk_rgb(rk_plain.accent), LV_PART_INDICATOR);
    lv_obj_align(vol_bar, LV_ALIGN_BOTTOM_MID, 0, -10);
    lv_obj_add_flag(vol_overlay, LV_OBJ_FLAG_HIDDEN);

    toast_box = rk_filled(root_scr, 62, 54, 236, 40, 20, 0xFFFFFF);
    toast_lbl = rk_words(toast_box, 10, (40 - rk_tall(F16)) / 2, 216, 1, F16, 0x000000, toast_msg);
    if (toast_hide_at && (int32_t)(app_now_ms() - toast_hide_at) < 0 && toast_msg[0])
        lv_obj_clear_flag(toast_box, LV_OBJ_FLAG_HIDDEN);
    else
        lv_obj_add_flag(toast_box, LV_OBJ_FLAG_HIDDEN);
}

/* ---------- Master page renderer ---------- */
static void render_page(void)
{
    if (!root_scr)
        return;
    bar_dragging = false;
    clear_thumb_bindings();
    full_pic.obj = NULL;
    dot_pic.obj = NULL;
    spotify_logo_pic.obj = NULL;
    ytm_logo_pic.obj = NULL;
    v_play_ico = NULL;
    v_mini_play_ico = NULL;
    v_like_ico = NULL;
    v_now_lbl = NULL;
    v_dur_lbl = NULL;
    v_bar_fill = NULL;
    v_bar_knob = NULL;
    v_lyrics_list = NULL;
    v_shift_lbl = NULL;
    v_typed_lbl = NULL;
    v_kb_matrix = NULL;
    v_detail_glow = NULL;
    v_active_list = NULL;
    memset(v_lyric_rows, 0, sizeof(v_lyric_rows));

    lv_obj_clean(root_scr);

    switch (cur_nav()->page) {
    case PG_HOME:        build_page_home(); break;
    case PG_YTM_HOME:    build_page_ytm_home(); break;
    case PG_SD_HOME:     build_page_sd_home(); break;
    case PG_COLLECTIONS: build_page_collections(); break;
    case PG_TRACKS:      build_page_tracks(); break;
    case PG_PLAYER:      build_page_player(); break;
    case PG_LYRICS:      build_page_lyrics(); break;
    case PG_QUEUE:       build_page_queue(); break;
    case PG_SEARCH:      build_page_search(); break;
    case PG_ACCOUNT:     build_page_account(); break;
    }

    rebuild_overlays();
    if (vol_hide_at && (int32_t)(app_now_ms() - vol_hide_at) < 0)
        lv_obj_clear_flag(vol_overlay, LV_OBJ_FLAG_HIDDEN);
}

/* ---------- Universal Rimakata Gesture Handling ---------- */
static bool swipe_fired_this_press;
static bool touch_tracking;
static lv_coord_t touch_start_x, touch_start_y;
static lv_coord_t touch_last_x, touch_last_y;

static void dispatch_swipe(lv_dir_t dir, lv_coord_t start_x)
{
    (void)start_x;
    page_id_t pg = cur_nav()->page;

    if (pg == PG_SEARCH)
        return; /* never steal swipes on keyboard */

    /* Left->right swipe exits app only on Home; subpages navigate back cleanly. */
    if (dir == LV_DIR_RIGHT) {
        if (pg == PG_HOME)
            app_request_exit();
        else
            go_back(0);
        return;
    }

    if (pg == PG_PLAYER) {
        if (dir == LV_DIR_TOP) {
            act_open_lyrics(0);
        } else if (dir == LV_DIR_BOTTOM) {
            go_back(0);
        } else if (dir == LV_DIR_LEFT) {
            ui_next_track();
        }
        return;
    }

    if (pg == PG_LYRICS) {
        if (dir == LV_DIR_LEFT)
            ui_next_track();
        return;
    }

    if (dir == LV_DIR_LEFT && current_track.id[0]) {
        act_open_player(0);
    }
}

static void on_root_gesture(lv_event_t *e)
{
    (void)e;
    if (swipe_fired_this_press)
        return;
    page_id_t pg = cur_nav()->page;
    if (pg == PG_PLAYER && (bar_dragging || (touch_start_y >= 175 && touch_start_y <= 245)))
        return;
    lv_indev_t *indev = lv_indev_get_act();
    if (!indev)
        return;
    lv_dir_t dir = lv_indev_get_gesture_dir(indev);
    if (dir == LV_DIR_NONE)
        return;
    swipe_fired_this_press = true;
    dispatch_swipe(dir, touch_tracking ? touch_start_x : 0);
}

void ui_on_touch_feedback(uint8_t event, lv_coord_t x, lv_coord_t y)
{
    if (event == LV_EVENT_PRESS_LOST) {
        touch_tracking = false;
        return;
    }
    if (event == LV_EVENT_PRESSED) {
        if (!root_scr || lv_scr_act() != root_scr) {
            touch_tracking = false;
            return;
        }
        swipe_fired_this_press = false;
        touch_tracking = true;
        touch_start_x = touch_last_x = x;
        touch_start_y = touch_last_y = y;
        return;
    }
    if (!touch_tracking)
        return;
    if (!root_scr || lv_scr_act() != root_scr) {
        touch_tracking = false;
        return;
    }
    if (event == LV_EVENT_PRESSING) {
        touch_last_x = x;
        touch_last_y = y;
        if (swipe_fired_this_press || !root_scr || lv_scr_act() != root_scr)
            return;
        page_id_t pg = cur_nav()->page;
        if (pg == PG_SEARCH || (pg == PG_PLAYER && (bar_dragging || (touch_start_y >= 175 && touch_start_y <= 245))))
            return;
        int dx = (int)x - (int)touch_start_x;
        int dy = (int)y - (int)touch_start_y;
        int ady = dy < 0 ? -dy : dy;
        /* Immediate mid-swipe exit for decisive left->right drag (no waiting to lift thumb) */
        if (dx >= 65 && dx * 4 >= ady * 5) {
            swipe_fired_this_press = true;
            dispatch_swipe(LV_DIR_RIGHT, touch_start_x);
        }
        return;
    }
    if (event == LV_EVENT_RELEASED) {
        touch_last_x = x;
        touch_last_y = y;
        touch_tracking = false;
        if (swipe_fired_this_press || !root_scr || lv_scr_act() != root_scr)
            return;
        page_id_t pg = cur_nav()->page;
        if (pg == PG_SEARCH || (pg == PG_PLAYER && (bar_dragging || (touch_start_y >= 175 && touch_start_y <= 245))))
            return;
        int dx = (int)touch_last_x - (int)touch_start_x;
        int dy = (int)touch_last_y - (int)touch_start_y;
        int adx = dx < 0 ? -dx : dx;
        int ady = dy < 0 ? -dy : dy;
        /* Reliable fallback for short, slow, or slightly curved thumb swipes */
        if (adx >= 38 && adx > ady) {
            swipe_fired_this_press = true;
            dispatch_swipe(dx > 0 ? LV_DIR_RIGHT : LV_DIR_LEFT, touch_start_x);
        } else if (pg == PG_PLAYER && ady >= 55 && ady > adx) {
            swipe_fired_this_press = true;
            dispatch_swipe(dy > 0 ? LV_DIR_BOTTOM : LV_DIR_TOP, touch_start_x);
        }
    }
}

/* ---------- Public UI API ---------- */
void ui_create(void)
{
    root_scr = lv_obj_create(NULL);
    lv_obj_clear_flag(root_scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(root_scr, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_set_style_bg_color(root_scr, rk_rgb(0x000000), 0);
    lv_obj_set_style_bg_opa(root_scr, LV_OPA_COVER, 0);
    lv_obj_add_event_cb(root_scr, on_root_gesture, LV_EVENT_GESTURE, NULL);

    nav_depth = 0;
    memset(nav_stack, 0, sizeof(nav_stack));
    nav_stack[0].page = PG_HOME;
    render_page();
    lv_scr_load(root_scr);
}

void ui_set_status(const char *text)
{
    if (!text || !text[0])
        return;
    if (strcmp(text, "DAC init failed") == 0 ||
        strcmp(text, "Backend failed to start") == 0 ||
        strcmp(text, "Backend stopped") == 0) {
        show_toast(text);
    }
}

void ui_show_volume(unsigned int volume_percent)
{
    if (!vol_overlay || !vol_lbl || !vol_bar)
        return;
    char buf[32];
    snprintf(buf, sizeof(buf), "Vol %u%%", volume_percent);
    rk_set_words(vol_lbl, buf);
    lv_bar_set_value(vol_bar, (int32_t)volume_percent, LV_ANIM_OFF);
    lv_obj_clear_flag(vol_overlay, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(vol_overlay);
    vol_hide_at = app_now_ms() + 1800U;
}

void ui_on_wifi_changed(bool connected)
{
    wifi_ok = connected;
    if (cur_nav()->page == PG_HOME || cur_nav()->page == PG_ACCOUNT)
        render_page();
}

void ui_on_cookie_status(bool valid, const char *detail)
{
    cookie_ok = valid;
    snprintf(cookie_detail, sizeof(cookie_detail), "%s", detail && detail[0] ? detail : (valid ? "Aktif" : "Belum ada"));
    if (cur_nav()->page == PG_HOME || cur_nav()->page == PG_ACCOUNT)
        render_page();
}

void ui_on_spotify_status(bool valid, const char *detail)
{
    spotify_ok = valid;
    snprintf(spotify_detail, sizeof(spotify_detail), "%s", detail && detail[0] ? detail : (valid ? "Aktif" : "Belum ada"));
    if (cur_nav()->page == PG_HOME || cur_nav()->page == PG_ACCOUNT)
        render_page();
}

void ui_on_source_changed(const char *source)
{
    if (!source)
        return;
    snprintf(active_source, sizeof(active_source), "%s", strcmp(source, "spotify") == 0 ? "spotify" : "ytm");
    if (cur_nav()->page == PG_HOME || cur_nav()->page == PG_ACCOUNT)
        render_page();
}

static bool is_collection_browse_kind(const char *kind)
{
    return kind && (strcmp(kind, "playlists") == 0 || strcmp(kind, "albums") == 0 || strcmp(kind, "artists") == 0);
}

void ui_on_browse_clear(const char *kind, const char *browse_id)
{
    (void)browse_id;
    nav_entry_t *nav = cur_nav();
    if (is_collection_browse_kind(kind)) {
        if (nav->page != PG_COLLECTIONS || is_sd_kind(nav->kind))
            return;
        last_sd_col_kind[0] = '\0';
        col_count = 0;
        col_error[0] = '\0';
    } else {
        if (nav->page != PG_TRACKS || is_sd_kind(nav->kind) || strcmp(nav->kind, "search") == 0)
            return;
        last_sd_track_kind[0] = '\0';
        last_sd_track_id[0] = '\0';
        snprintf(list_owner_kind, sizeof(list_owner_kind), "%s", kind ? kind : "");
        snprintf(list_owner_title, sizeof(list_owner_title), "%s", nav->title);
        list_count = 0;
        list_error[0] = '\0';
    }
}

void ui_on_browse_item(const bitdisc_item *item)
{
    if (!item || col_count >= BITDISC_MAX_ITEMS)
        return;
    if (cur_nav()->page != PG_COLLECTIONS || is_sd_kind(cur_nav()->kind))
        return;
    col_items[col_count++] = *item;
}

void ui_on_browse_track(const bitdisc_track *track)
{
    if (!track || list_count >= BITDISC_MAX_TRACKS)
        return;
    nav_entry_t *nav = cur_nav();
    if (nav->page != PG_TRACKS || is_sd_kind(nav->kind) || strcmp(nav->kind, "search") == 0)
        return;
    bitdisc_track cp = *track;
    if (strcmp(nav->kind, "liked") == 0 || strcmp(nav->kind, "yt_liked") == 0)
        cp.liked = true;
    list_tracks[list_count++] = cp;
}

void ui_on_browse_done(const char *kind, int count)
{
    (void)count;
    nav_entry_t *nav = cur_nav();
    if (is_collection_browse_kind(kind)) {
        if (nav->page != PG_COLLECTIONS || is_sd_kind(nav->kind))
            return;
        col_loading = false;
        render_page();
    } else {
        if (nav->page != PG_TRACKS || is_sd_kind(nav->kind) || strcmp(nav->kind, "search") == 0)
            return;
        list_loading = false;
        if (strcmp(kind, "detail") == 0 && nav->thumb_url[0]) {
            backend_thumb(nav->browse_id, "", nav->thumb_url, false);
        } else if (!has_mid_cover && list_count > 0 && strcmp(kind, "search") != 0) {
            backend_thumb(list_tracks[0].id, list_tracks[0].id, list_tracks[0].thumb_url, false);
        }
        render_page();
    }
}

void ui_on_browse_error(const char *kind, const char *message)
{
    nav_entry_t *nav = cur_nav();
    if (is_collection_browse_kind(kind)) {
        if (nav->page != PG_COLLECTIONS || is_sd_kind(nav->kind))
            return;
        col_loading = false;
        snprintf(col_error, sizeof(col_error), "%s", message ? message : "Gagal memuat");
        render_page();
    } else {
        if (nav->page != PG_TRACKS || is_sd_kind(nav->kind) || strcmp(nav->kind, "search") == 0)
            return;
        list_loading = false;
        snprintf(list_error, sizeof(list_error), "%s", message ? message : "Gagal memuat");
        render_page();
    }
}

void ui_on_liked(const char *id, bool liked)
{
    if (!id)
        return;
    for (size_t i = 0; i < queue_count; ++i) {
        if (strcmp(queue_tracks[i].id, id) == 0)
            queue_tracks[i].liked = liked;
    }
    for (size_t i = 0; i < orig_queue_count; ++i) {
        if (strcmp(orig_queue_tracks[i].id, id) == 0)
            orig_queue_tracks[i].liked = liked;
    }
    if (strcmp(current_track.id, id) == 0) {
        current_track.liked = liked;
        current_liked = liked;
        if (v_like_ico) {
            lv_label_set_text(v_like_ico, liked ? IC_FAVORITE : IC_FAVORITE_BORDER);
            lv_obj_set_style_text_color(v_like_ico, rk_rgb(liked ? rk_plain.accent : 0xFFFFFF), 0);
        }
        bool is_sp = (strncmp(id, "sp:", 3) == 0);
        show_toast(liked ? (is_sp ? "Disukai di Spotify" : "Disukai di YT Music")
                         : "Dihapus dari Disukai");
    }
}

void ui_on_like_error(const char *id, const char *message)
{
    if (id && id[0] && strcmp(current_track.id, id) == 0) {
        current_liked = current_track.liked;
        if (v_like_ico) {
            lv_label_set_text(v_like_ico, current_liked ? IC_FAVORITE : IC_FAVORITE_BORDER);
            lv_obj_set_style_text_color(v_like_ico, rk_rgb(current_liked ? rk_plain.accent : 0xFFFFFF), 0);
        }
    }
    show_toast(message && message[0] ? message : "Gagal mengubah Disukai");
}

void ui_on_search_clear(void)
{
    if (cur_nav()->page != PG_TRACKS || strcmp(cur_nav()->kind, "search") != 0)
        return;
    last_sd_track_kind[0] = '\0';
    last_sd_track_id[0] = '\0';
    snprintf(list_owner_kind, sizeof(list_owner_kind), "search");
    snprintf(list_owner_title, sizeof(list_owner_title), "%s", cur_nav()->title);
    list_count = 0;
    list_error[0] = '\0';
}

void ui_on_search_track(const bitdisc_track *track)
{
    if (!track || list_count >= BITDISC_MAX_TRACKS)
        return;
    if (cur_nav()->page != PG_TRACKS || strcmp(cur_nav()->kind, "search") != 0)
        return;
    list_tracks[list_count++] = *track;
}

void ui_on_search_done(int count)
{
    (void)count;
    if (cur_nav()->page != PG_TRACKS || strcmp(cur_nav()->kind, "search") != 0)
        return;
    list_loading = false;
    render_page();
}

void ui_on_search_error(const char *message)
{
    if (cur_nav()->page != PG_TRACKS || strcmp(cur_nav()->kind, "search") != 0)
        return;
    list_loading = false;
    snprintf(list_error, sizeof(list_error), "%s", message ? message : "Pencarian gagal");
    render_page();
}

void ui_on_cache_clear(void)
{
    if (cur_nav()->page == PG_TRACKS && strcmp(cur_nav()->kind, "offline") == 0)
        list_count = 0;
}

void ui_on_cache_item(const bitdisc_track *track)
{
    if (!track)
        return;
    if (cur_nav()->page == PG_TRACKS && strcmp(cur_nav()->kind, "offline") == 0 && list_count < BITDISC_MAX_TRACKS)
        list_tracks[list_count++] = *track;
}

void ui_on_cache_done(int count)
{
    (void)count;
    if (cur_nav()->page == PG_TRACKS && strcmp(cur_nav()->kind, "offline") == 0) {
        list_loading = false;
        render_page();
    }
}

void ui_on_sd_stats(int songs, int folders, int artists, int albums, int playlists)
{
    sd_songs_cnt = songs;
    sd_folders_cnt = folders;
    sd_artists_cnt = artists;
    sd_albums_cnt = albums;
    sd_playlists_cnt = playlists;
    sd_scanning = false;
    if (cur_nav()->page == PG_HOME || cur_nav()->page == PG_SD_HOME)
        render_page();
}

void ui_on_sd_clear(const char *kind)
{
    if (!kind || !is_sd_kind(cur_nav()->kind))
        return;
    if (strcmp(kind, "folders") == 0 || strcmp(kind, "artists") == 0 ||
        strcmp(kind, "albums") == 0 || strcmp(kind, "playlists") == 0) {
        if (cur_nav()->page != PG_COLLECTIONS)
            return;
        col_count = 0;
        col_error[0] = '\0';
    } else {
        if (cur_nav()->page != PG_TRACKS)
            return;
        list_count = 0;
        list_error[0] = '\0';
    }
}

void ui_on_sd_item(const bitdisc_item *item)
{
    if (!item || col_count >= BITDISC_MAX_ITEMS)
        return;
    if (cur_nav()->page != PG_COLLECTIONS || !is_sd_kind(cur_nav()->kind))
        return;
    col_items[col_count++] = *item;
}

void ui_on_sd_track(const bitdisc_track *track)
{
    if (!track || list_count >= BITDISC_MAX_TRACKS)
        return;
    if (cur_nav()->page != PG_TRACKS || !is_sd_kind(cur_nav()->kind))
        return;
    list_tracks[list_count++] = *track;
}

void ui_on_sd_list_done(const char *kind, int count)
{
    (void)count;
    if (!kind || !is_sd_kind(cur_nav()->kind))
        return;
    if (strcmp(kind, "folders") == 0 || strcmp(kind, "artists") == 0 ||
        strcmp(kind, "albums") == 0 || strcmp(kind, "playlists") == 0) {
        if (cur_nav()->page == PG_COLLECTIONS) {
            col_loading = false;
            render_page();
        }
    } else {
        if (cur_nav()->page == PG_TRACKS) {
            list_loading = false;
            if (list_count > 0)
                backend_thumb(list_tracks[0].id, list_tracks[0].id, "", false);
            render_page();
        }
    }
}

void ui_on_play_ready(const bitdisc_track *track, uint32_t gen)
{
    if (!track || !current_track.id[0])
        return;
    if (strcmp(current_track.id, track->id) != 0)
        return;
    if (gen != 0 && gen != fetch_gen)
        return;
    char prev_thumb[sizeof(current_track.thumb_url)];
    int prev_dur = current_track.duration_sec;
    bool prev_liked = current_track.liked;
    snprintf(prev_thumb, sizeof(prev_thumb), "%s", current_track.thumb_url);
    current_track = *track;
    current_track.liked = prev_liked;
    if (!current_track.thumb_url[0] && prev_thumb[0])
        snprintf(current_track.thumb_url, sizeof(current_track.thumb_url), "%s", prev_thumb);
    if (current_track.duration_sec <= 0 && prev_dur > 0)
        current_track.duration_sec = prev_dur;
    player_play_file(current_track.path, current_track.duration_sec);
    backend_cover(current_track.id);
    backend_lyrics(current_track.artist, current_track.title, current_track.duration_sec, current_track.id);
    if (cur_nav()->page == PG_PLAYER)
        render_page();
}

void ui_on_download_done(const char *id, const char *path)
{
    if (!id || !path)
        return;
    for (size_t i = 0; i < queue_count; ++i) {
        if (strcmp(queue_tracks[i].id, id) == 0) {
            snprintf(queue_tracks[i].path, sizeof(queue_tracks[i].path), "%s", path);
            queue_tracks[i].cached = true;
        }
    }
    for (size_t i = 0; i < orig_queue_count; ++i) {
        if (strcmp(orig_queue_tracks[i].id, id) == 0) {
            snprintf(orig_queue_tracks[i].path, sizeof(orig_queue_tracks[i].path), "%s", path);
            orig_queue_tracks[i].cached = true;
        }
    }
    if (strcmp(current_track.id, id) == 0)
        prefetch_neighbors();
}

void ui_on_play_error(const char *message)
{
    show_toast(message && message[0] ? message : "Gagal memutar");
}

void ui_on_cover_ready(const char *id, const char *full_path, const char *dot_path,
                       uint32_t wash_hex, uint32_t accent_hex)
{
    if (!id || strcmp(current_track.id, id) != 0)
        return;
    if (wash_hex)
        current_wash = wash_hex;
    if (accent_hex)
        current_accent = accent_hex;
    has_full_cover = load_raw_file(full_path, full_cover_buf, FULL_COVER_SIZE);
    has_dot_cover = load_raw_file(dot_path, dot_cover_buf, DOT_SIZE);

    if (cur_nav()->page == PG_PLAYER && full_pic.obj && has_full_cover)
        rk_picture_set(&full_pic, full_cover_buf, FULL_COVER_DIM, false);
    if (dot_pic.obj && has_dot_cover)
        rk_picture_set(&dot_pic, dot_cover_buf, DOT_DIM, true);
    if (cur_nav()->page == PG_LYRICS)
        render_page();
}

void ui_on_thumb_ready(const char *key, const char *thumb_path, const char *mid_path, uint32_t wash_hex)
{
    (void)mid_path;
    if (!key)
        return;
    for (int i = 0; i < THUMB_SLOTS; ++i) {
        if (strcmp(thumb_slots[i].key, key) == 0) {
            if (load_raw_file(thumb_path, thumb_slots[i].pixels, THUMB_SIZE)) {
                thumb_slots[i].valid = true;
                if (thumb_slots[i].pic.obj)
                    rk_picture_set(&thumb_slots[i].pic, thumb_slots[i].pixels, THUMB_DIM, true);
            }
        }
    }
    if (cur_nav()->page == PG_TRACKS && mid_cover_key[0] && strcmp(key, mid_cover_key) == 0) {
        has_mid_cover = true;
        if (wash_hex)
            mid_cover_wash = wash_hex;
        if (v_detail_glow)
            lv_obj_set_style_bg_color(v_detail_glow, rk_rgb(mid_cover_wash), 0);
    }
}

void ui_on_lyric_clear(const char *track_id)
{
    if (track_id && track_id[0] && strcmp(track_id, current_track.id) != 0)
        return;
    lyric_count = 0;
    lyrics_synced = false;
    lyric_offset_ms = 0;
    last_lyric_idx = -1;
    force_lyric_sync = false;
    if (cur_nav()->page == PG_LYRICS)
        render_page();
}

void ui_on_lyric_line(uint32_t time_ms, const char *text, const char *track_id)
{
    if (track_id && track_id[0] && strcmp(track_id, current_track.id) != 0)
        return;
    if (lyric_count >= BITDISC_MAX_LYRICS || !text)
        return;
    lyrics[lyric_count].time_ms = time_ms;
    snprintf(lyrics[lyric_count].text, sizeof(lyrics[lyric_count].text), "%s", text);
    lyric_count++;
}

void ui_on_lyric_done(int count, bool synced, const char *track_id)
{
    (void)count;
    if (track_id && track_id[0] && strcmp(track_id, current_track.id) != 0)
        return;
    lyrics_synced = synced;
    if (!synced) {
        for (size_t i = 0; i < lyric_count; ++i) {
            if (lyrics[i].time_ms > 0) {
                lyrics_synced = true;
                break;
            }
        }
    }
    last_lyric_idx = -1;
    force_lyric_sync = lyrics_synced && (lyric_count > 0);
    if (cur_nav()->page == PG_LYRICS)
        render_page();
}

void ui_on_diag_info(const char *ip, const char *dns, const char *proxy_st,
                     const char *ytm_st, const char *cache_st, const char *last_err)
{
    (void)proxy_st;
    diag_loading = false;
    snprintf(diag_ip, sizeof(diag_ip), "%s", ip && ip[0] ? ip : "-");
    snprintf(diag_dns, sizeof(diag_dns), "%s", dns && dns[0] ? dns : "-");
    snprintf(diag_ytm, sizeof(diag_ytm), "%s", ytm_st && ytm_st[0] ? ytm_st : "-");
    snprintf(diag_cache, sizeof(diag_cache), "%s", cache_st && cache_st[0] ? cache_st : "-");
    snprintf(diag_log, sizeof(diag_log), "%s", last_err && last_err[0] ? last_err : "-");
    if (cur_nav()->page == PG_ACCOUNT)
        render_page();
}

void ui_next_track(void)
{
    if (queue_count == 0)
        return;
    int next = (queue_index + 1) % (int)queue_count;
    start_queue_index(next);
}

void ui_prev_track(void)
{
    if (queue_count == 0)
        return;
    int prev = (queue_index <= 0) ? ((int)queue_count - 1) : (queue_index - 1);
    start_queue_index(prev);
}

void ui_toggle_play_pause(void)
{
    player_state_t st = player_get_state(NULL, NULL, NULL);
    if (st == PLAYER_PLAYING || st == PLAYER_PAUSED || st == PLAYER_LOADING) {
        player_toggle_pause();
    } else if (queue_count > 0 && queue_index >= 0) {
        start_queue_index(queue_index);
    }
}

void ui_poll(uint32_t now_ms)
{
    if (vol_hide_at && (int32_t)(now_ms - vol_hide_at) >= 0) {
        if (vol_overlay)
            lv_obj_add_flag(vol_overlay, LV_OBJ_FLAG_HIDDEN);
        vol_hide_at = 0;
    }
    if (toast_hide_at && (int32_t)(now_ms - toast_hide_at) >= 0) {
        if (toast_box)
            lv_obj_add_flag(toast_box, LV_OBJ_FLAG_HIDDEN);
        toast_hide_at = 0;
    }

    uint32_t elapsed = 0;
    uint32_t duration = 0;
    player_state_t st = player_get_state(&elapsed, &duration, NULL);

    const char *play_sym = (st == PLAYER_PLAYING || st == PLAYER_LOADING) ? IC_PAUSE : IC_PLAY_ARROW;
    if (v_play_ico)
        rk_set_words(v_play_ico, play_sym);
    if (v_mini_play_ico)
        rk_set_words(v_mini_play_ico, play_sym);

    if (st != last_state) {
        if (st == PLAYER_FINISHED) {
            if (repeat_mode == REPEAT_ONE && queue_index >= 0) {
                start_queue_index(queue_index);
            } else if (queue_count > 0 && (repeat_mode == REPEAT_ALL || queue_index + 1 < (int)queue_count)) {
                ui_next_track();
            }
        } else if (st == PLAYER_ERROR) {
            show_toast(player_get_last_error());
        }
        last_state = st;
    }

    if (st == PLAYER_PLAYING || st == PLAYER_PAUSED) {
        if (duration == 0 && current_track.duration_sec > 0)
            duration = (uint32_t)current_track.duration_sec * 1000U;

        if (!bar_dragging && cur_nav()->page == PG_PLAYER) {
            if (duration != last_shown_dur && v_dur_lbl) {
                last_shown_dur = duration;
                char dbuf[16] = "";
                if (duration > 0)
                    format_time(dbuf, sizeof(dbuf), duration);
                rk_set_words(v_dur_lbl, dbuf);
            }
            uint32_t sec = elapsed / 1000U;
            if (sec != last_shown_sec || calc_bar_width(elapsed, duration) != last_bar_w) {
                last_shown_sec = sec;
                update_seekbar_visual(elapsed, duration);
            }
        }

        if (lyric_count > 0 && lyrics_synced) {
            int32_t adj = (int32_t)elapsed + lyric_offset_ms;
            if (adj < 0)
                adj = 0;
            uint32_t target_ms = (uint32_t)adj;
            int found = -1;
            for (size_t i = 0; i < lyric_count; ++i) {
                if (lyrics[i].time_ms <= target_ms)
                    found = (int)i;
                else
                    break;
            }
            if (found != last_lyric_idx || force_lyric_sync) {
                lv_anim_enable_t anim = (last_lyric_idx < 0 || found < 0) ? LV_ANIM_OFF : LV_ANIM_ON;
                force_lyric_sync = false;
                apply_active_lyric(found, anim);
            }
        }
    } else {
        last_shown_sec = UINT32_MAX;
        last_bar_w = -1;
    }
}
