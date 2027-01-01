#define MAKE_NEW_FIIO_DECODER
#include "fiio_decoder.h"
#include "app.h"
#include "audio_out.h"

#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef FIIO_DECODER_PATH
#define FIIO_DECODER_PATH "/usr/lib/libfiio_decoder.so"
#endif

#define PCM_CHANNELS 2U
#define BLOCK_FRAMES 512U
#define DECODE_EOF (-1)

typedef struct {
    void *library;
    __typeof__(wzInitAllFileHandle) *init;
    __typeof__(WzCloseAllFileHandle) *shutdown;
    __typeof__(GetAudioMediaInfo) *info;
    __typeof__(AudioCodecOpen) *open;
    __typeof__(AudioCodecRead) *read;
    __typeof__(AudioCodecSeek) *seek;
    __typeof__(AudioCodecClose) *close;
} decoder_api;

static disc_hw_audio *hw_audio;
static pthread_mutex_t dac_lock = PTHREAD_MUTEX_INITIALIZER;

static pthread_mutex_t cmd_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cmd_cond = PTHREAD_COND_INITIALIZER;
static pthread_t worker;
static bool worker_started;
static bool quit_requested;
static uint32_t pending_gen;
static char pending_path[256];
static int pending_fallback_sec;
static bool has_pending_play;

static atomic_bool stop_requested;
static atomic_bool pause_requested;
static atomic_int seek_requested_ms = -1;
static atomic_bool seek_in_progress = false;
static atomic_int current_state = PLAYER_IDLE;
static atomic_uint current_volume = 65;
static atomic_uint current_elapsed_ms = 0;
static atomic_uint current_duration_ms = 0;
static atomic_int current_rate = 48000;
static pthread_mutex_t err_lock = PTHREAD_MUTEX_INITIALIZER;
static char last_player_err[64] = "DAC error";

static void set_player_error(const char *ui_msg, const char *log_fmt, ...)
{
    if (ui_msg && ui_msg[0]) {
        pthread_mutex_lock(&err_lock);
        snprintf(last_player_err, sizeof(last_player_err), "%s", ui_msg);
        pthread_mutex_unlock(&err_lock);
    }
    if (log_fmt && log_fmt[0]) {
        FILE *fp = fopen("/tmp/sdcard/bitdisc.log", "a");
        if (fp) {
            time_t now = time(NULL);
            struct tm *tm = localtime(&now);
            if (tm)
                fprintf(fp, "[%02d:%02d:%02d] [player] ", tm->tm_hour, tm->tm_min, tm->tm_sec);
            else
                fprintf(fp, "[player] ");
            va_list ap;
            va_start(ap, log_fmt);
            vfprintf(fp, log_fmt, ap);
            va_end(ap);
            fputc('\n', fp);
            fclose(fp);
        }
    }
}

static unsigned int volume_to_attenuation(unsigned int percent)
{
    if (percent > 100U)
        percent = 100U;
    if (percent == 0U)
        return 255U;
    return 200U - (percent * 180U) / 100U;
}

static int apply_volume_locked(unsigned int percent)
{
    if (!hw_audio)
        return -ENODEV;
    if (percent == 0U) {
        int rc = disc_hw_audio_set_attenuation(hw_audio, 255U, 255U);
        if (rc == 0)
            rc = disc_hw_audio_set_mute(hw_audio, 1);
        return rc;
    }
    unsigned int att = volume_to_attenuation(percent);
    int rc = disc_hw_audio_set_attenuation(hw_audio, att, att);
    if (rc == 0)
        rc = disc_hw_audio_set_mute(hw_audio, 0);
    return rc;
}

static bool load_decoder(decoder_api *decoder)
{
    decoder->library = dlopen(FIIO_DECODER_PATH, RTLD_NOW | RTLD_LOCAL);
    if (!decoder->library) {
        fprintf(stderr, "Load FiiO decoder failed: %s\n", dlerror());
        return false;
    }
    decoder->init = dlsym(decoder->library, "wzInitAllFileHandle");
    decoder->shutdown = dlsym(decoder->library, "WzCloseAllFileHandle");
    decoder->info = dlsym(decoder->library, "GetAudioMediaInfo");
    decoder->open = dlsym(decoder->library, "AudioCodecOpen");
    decoder->read = dlsym(decoder->library, "AudioCodecRead");
    decoder->seek = dlsym(decoder->library, "AudioCodecSeek");
    decoder->close = dlsym(decoder->library, "AudioCodecClose");
    return decoder->init && decoder->shutdown && decoder->info &&
           decoder->open && decoder->read && decoder->close;
}

static void free_media_info(struct MediaInfo *info)
{
    if (!info)
        return;
    free(info->title);
    free(info->artist);
    free(info->album);
    free(info->style);
    free(info->album_artist);
    free(info->data);
    free(info->disc);
    free(info->track);
    free(info->lrc);
    free(info->cue_sheet);
    free(info);
}

static off_t file_size_of(const char *path)
{
    struct stat st;
    if (stat(path, &st) == 0)
        return st.st_size;
    return -1;
}

static bool is_downloading(const char *path)
{
    char marker[300];
    snprintf(marker, sizeof(marker), "%s.downloading", path);
    return access(marker, F_OK) == 0;
}

static uint64_t monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void unmute_dac_locked(void)
{
    if (hw_audio && atomic_load(&current_volume) > 0U)
        (void)disc_hw_audio_set_mute(hw_audio, 0);
}

static void mute_dac(void)
{
    pthread_mutex_lock(&dac_lock);
    if (hw_audio)
        (void)disc_hw_audio_set_mute(hw_audio, 1);
    pthread_mutex_unlock(&dac_lock);
}

static void setup_dac_rate_and_unmute(int rate, bool force_rate)
{
    pthread_mutex_lock(&dac_lock);
    if (hw_audio) {
        if (force_rate)
            (void)disc_hw_audio_set_rate(hw_audio, (unsigned int)rate);
        (void)apply_volume_locked(atomic_load(&current_volume));
    }
    pthread_mutex_unlock(&dac_lock);
}

static player_state_t stream_track(const decoder_api *decoder, int handle,
                                   const char *path, off_t opened_size,
                                   audio_out *output, unsigned int rate,
                                   uint64_t *frames_io, bool *hit_eof_io,
                                   int *reopen_seek_ms_io)
{
    int32_t samples[BLOCK_FRAMES * PCM_CHANNELS];
    unsigned int empty_reads = 0;
    uint64_t frames_played = *frames_io;
    bool wrote_audio = frames_played > 0;
    *hit_eof_io = false;
    *reopen_seek_ms_io = -1;

    uint64_t pace_start_wall = monotonic_ms();
    uint64_t pace_frames = 0;
    int unpaced_recoveries = 0;
    bool was_paused = false;
    while (!atomic_load(&stop_requested)) {
        int seek_ms = atomic_exchange(&seek_requested_ms, -1);
        if (seek_ms >= 0 && decoder->seek) {
            atomic_store(&seek_in_progress, true);
            off_t cur_size = file_size_of(path);
            if (cur_size > opened_size) {
                /* File grew since open (progressive download): reopen so seek sees full range */
                mute_dac();
                audio_out_flush(output);
                *frames_io = frames_played;
                *reopen_seek_ms_io = seek_ms;
                return PLAYER_IDLE;
            }
            if (decoder->seek(handle, (double)seek_ms) >= 0) {
                mute_dac();
                audio_out_flush(output);
                if (!atomic_load(&pause_requested))
                    setup_dac_rate_and_unmute((int)rate, false);
                frames_played = ((uint64_t)seek_ms * (uint64_t)rate + 999ULL) / 1000ULL;
                pace_start_wall = monotonic_ms();
                pace_frames = 0;
                atomic_store(&current_elapsed_ms, (uint32_t)seek_ms);
                atomic_store(&seek_in_progress, false);
            } else {
                /* Fallback: reopen fresh handle and retry seek (handles backward seek / growing file) */
                mute_dac();
                audio_out_flush(output);
                *frames_io = frames_played;
                *reopen_seek_ms_io = seek_ms;
                return PLAYER_IDLE;
            }
        }
        if (atomic_load(&pause_requested)) {
            if (!was_paused) {
                mute_dac();
                audio_out_pause(output);
                was_paused = true;
            }
            atomic_store(&current_state, PLAYER_PAUSED);
            usleep(10000);
            continue;
        }
        if (was_paused) {
            audio_out_flush(output);
            setup_dac_rate_and_unmute((int)rate, true);
            was_paused = false;
            pace_start_wall = monotonic_ms();
            pace_frames = 0;
            atomic_store(&current_state, PLAYER_PLAYING);
        }

        int bytes = decoder->read(handle, (char *)samples, (int)sizeof(samples));
        if (bytes == 0 && ++empty_reads <= 25) {
            usleep(5000);
            continue;
        }
        if (bytes == DECODE_EOF && wrote_audio) {
            *frames_io = frames_played;
            *hit_eof_io = true;
            return PLAYER_FINISHED;
        }

        const int frame_bytes = (int)(PCM_CHANNELS * sizeof(samples[0]));
        if (bytes <= 0 || bytes > (int)sizeof(samples) || (bytes % frame_bytes) != 0) {
            /* If decoder lost handle state after pause/seek or stream is still growing, reopen cleanly. */
            if (wrote_audio && decoder->seek) {
                *frames_io = frames_played;
                *reopen_seek_ms_io = (int)((frames_played * 1000ULL) / (uint64_t)rate);
                return PLAYER_IDLE;
            }
            if (!wrote_audio && is_downloading(path)) {
                *frames_io = 0;
                *reopen_seek_ms_io = 0;
                return PLAYER_IDLE;
            }
            set_player_error("Decoder error", "read failed bytes=%d path=%s size=%lld dl=%d",
                             bytes, path, (long long)file_size_of(path), is_downloading(path) ? 1 : 0);
            *frames_io = frames_played;
            return PLAYER_ERROR;
        }

        unsigned int frames = (unsigned int)(bytes / frame_bytes);
        if (audio_out_write(output, samples, frames) != 0) {
            set_player_error("DAC error", "audio_out_write failed rate=%u path=%s", rate, path);
            *frames_io = frames_played;
            return PLAYER_ERROR;
        }

        frames_played += frames;
        pace_frames += frames;
        /* Detect silent unpaced PCM swallow (tinyalsa returning 0 without DMA blocking) */
        if (rate > 0 && pace_frames >= (uint64_t)rate) {
            uint64_t wall_ms = monotonic_ms() - pace_start_wall;
            if (wall_ms < 250ULL) {
                if (++unpaced_recoveries <= 2) {
                    set_player_error(NULL, "unpaced PCM detected (%llu frames in %llums), reopening rate=%u",
                                     (unsigned long long)pace_frames, (unsigned long long)wall_ms, rate);
                    mute_dac();
                    audio_out_flush(output);
                    setup_dac_rate_and_unmute((int)rate, true);
                    pace_start_wall = monotonic_ms();
                    pace_frames = 0;
                } else {
                    set_player_error("DAC error", "unpaced PCM persisted rate=%u path=%s", rate, path);
                    *frames_io = frames_played;
                    return PLAYER_ERROR;
                }
            } else {
                pace_start_wall = monotonic_ms();
                pace_frames = 0;
                unpaced_recoveries = 0;
            }
        }
        if (rate > 0)
            atomic_store(&current_elapsed_ms, (uint32_t)((frames_played * 1000ULL) / rate));
        atomic_store(&current_state, PLAYER_PLAYING);
        wrote_audio = true;
        empty_reads = 0;
    }
    *frames_io = frames_played;
    return PLAYER_IDLE;
}

static player_state_t play_track(const decoder_api *decoder, char *path, int fallback_sec, int *last_dac_rate)
{
    struct MediaInfo *info = NULL;
    int info_rc = decoder->info(path, &info);
    if ((info_rc <= 0 || !info || info->sampleRate <= 0) && is_downloading(path)) {
        for (int w = 0; w < 20 && !atomic_load(&stop_requested); ++w) {
            if (info) {
                free_media_info(info);
                info = NULL;
            }
            usleep(100000);
            info_rc = decoder->info(path, &info);
            if (info_rc > 0 && info && info->sampleRate > 0)
                break;
            if (!is_downloading(path))
                break;
        }
    }
    int rate = (info_rc > 0 && info && info->sampleRate > 0) ? info->sampleRate : 44100;
    int channels = (info_rc > 0 && info && info->channels > 0) ? info->channels : 2;
    int info_dur = (info_rc > 0 && info && info->duration > 0) ? info->duration : 0;
    free_media_info(info);

    int duration_sec = info_dur;
    if (is_downloading(path) && fallback_sec > 0) {
        duration_sec = fallback_sec;
    } else if (duration_sec <= 0) {
        duration_sec = fallback_sec;
    } else if (fallback_sec > 0) {
        int diff = duration_sec - fallback_sec;
        if (diff < 0)
            diff = -diff;
        /* Avoid bogus VBR MP3 / partial MP4 header durations (e.g. 3:34 on a 10:13 song). */
        if (diff > 15)
            duration_sec = fallback_sec;
    }

    if (channels != 1 && channels != 2) {
        set_player_error("Format tidak didukung", "bad channels=%d path=%s info_rc=%d", channels, path, info_rc);
        return PLAYER_ERROR;
    }

    atomic_store(&current_rate, rate);
    atomic_store(&current_elapsed_ms, 0U);
    atomic_store(&current_duration_ms, duration_sec > 0 ? (uint32_t)duration_sec * 1000U : 0U);

    audio_out *output = NULL;
    int rc = 0;
    pthread_mutex_lock(&dac_lock);
    if (hw_audio) {
        (void)disc_hw_audio_set_mute(hw_audio, 1);
        rc = disc_hw_audio_set_rate(hw_audio, (unsigned int)rate);
        if (rc == 0)
            rc = apply_volume_locked(atomic_load(&current_volume));
    } else {
        rc = -ENODEV;
    }
    pthread_mutex_unlock(&dac_lock);
    if (rc == 0) {
        *last_dac_rate = rate;
    } else {
        set_player_error("DAC error", "set_rate %d failed: %s", rate, strerror(-rc));
        return PLAYER_ERROR;
    }
    output = audio_out_open((unsigned int)rate);
    if (!output) {
        *last_dac_rate = -1;
        set_player_error("DAC error", "audio_out_open failed rate=%d", rate);
        return PLAYER_ERROR;
    }
    pthread_mutex_lock(&dac_lock);
    unmute_dac_locked();
    pthread_mutex_unlock(&dac_lock);

    uint64_t frames_played = 0;
    player_state_t final_state = PLAYER_IDLE;
    int pending_seek_ms = -1;
    int eof_reopens = 0;
    int open_retries = 0;
    int zero_reopens = 0;
    int read_reopens = 0;
    uint64_t prev_reopen_frames = 0;
    off_t prev_reopen_size = -1;
    bool need_unmute = false;

    while (!atomic_load(&stop_requested)) {
        off_t opened_size = file_size_of(path);
        int handle = decoder->open(path, NULL, NULL, 0);
        if (handle < 0) {
            if (is_downloading(path) && open_retries++ < 15) {
                usleep(150000);
                continue;
            }
            set_player_error("Decoder error", "decoder open failed handle=%d path=%s size=%lld dl=%d",
                             handle, path, (long long)opened_size, is_downloading(path) ? 1 : 0);
            final_state = PLAYER_ERROR;
            break;
        }
        open_retries = 0;
        if (pending_seek_ms >= 0) {
            int target_ms = pending_seek_ms;
            pending_seek_ms = -1;
            if (target_ms == 0) {
                frames_played = 0;
                atomic_store(&current_elapsed_ms, 0U);
            } else if (decoder->seek && decoder->seek(handle, (double)target_ms) >= 0) {
                frames_played = ((uint64_t)target_ms * (uint64_t)rate + 999ULL) / 1000ULL;
                atomic_store(&current_elapsed_ms, (uint32_t)target_ms);
            } else if (frames_played > 0 && decoder->seek) {
                /* Target not downloaded yet or unsupported: resume from previous position */
                double pos_ms = (double)((frames_played * 1000ULL) / (uint64_t)rate);
                (void)decoder->seek(handle, pos_ms);
            }
            atomic_store(&seek_in_progress, false);
        } else if (frames_played > 0 && decoder->seek) {
            double pos_ms = (double)((frames_played * 1000ULL) / (uint64_t)rate);
            if (decoder->seek(handle, pos_ms) < 0) {
                decoder->close(handle);
                if (audio_out_drain(output) != 0)
                    audio_out_flush(output);
                final_state = PLAYER_FINISHED;
                break;
            }
        }

        if (need_unmute && !atomic_load(&pause_requested)) {
            setup_dac_rate_and_unmute((int)rate, false);
            need_unmute = false;
        }

        bool hit_eof = false;
        int reopen_seek_ms = -1;
        uint64_t before_frames = frames_played;
        final_state = stream_track(decoder, handle, path, opened_size, output,
                                   (unsigned int)rate, &frames_played, &hit_eof,
                                   &reopen_seek_ms);
        decoder->close(handle);

        if (reopen_seek_ms >= 0 && !atomic_load(&stop_requested)) {
            off_t now_sz = file_size_of(path);
            bool made_progress = (frames_played > before_frames) || (frames_played > prev_reopen_frames) ||
                                 (prev_reopen_size >= 0 && now_sz > prev_reopen_size);
            if (made_progress) {
                read_reopens = 0;
            } else if (++read_reopens > 6 && !is_downloading(path)) {
                set_player_error("Decoder error", "mid-track read failed after retries path=%s size=%lld",
                                 path, (long long)now_sz);
                final_state = PLAYER_ERROR;
                break;
            }
            prev_reopen_frames = frames_played;
            prev_reopen_size = now_sz;

            if (reopen_seek_ms == 0 && frames_played == 0) {
                if (++zero_reopens > 12) {
                    set_player_error("Decoder error", "stream unreadable after retries path=%s size=%lld",
                                     path, (long long)now_sz);
                    final_state = PLAYER_ERROR;
                    break;
                }
            } else {
                zero_reopens = 0;
            }
            pending_seek_ms = reopen_seek_ms;
            need_unmute = true;
            /* If still downloading and file hasn't grown yet, wait briefly before reopening */
            if (is_downloading(path) && now_sz <= opened_size) {
                for (int w = 0; w < 30 && !atomic_load(&stop_requested); ++w) {
                    usleep(50000);
                    if (file_size_of(path) > opened_size + 32768 || !is_downloading(path))
                        break;
                }
            }
            continue;
        }

        if (!hit_eof || atomic_load(&stop_requested))
            break;

        /* Progressive streaming continuation: if the file was still growing when opened,
         * wait briefly for more data and reopen+seek seamlessly to continue playing. */
        bool downloading = is_downloading(path);
        off_t now_size = file_size_of(path);
        if (downloading && now_size <= opened_size) {
            for (int w = 0; w < 80 && !atomic_load(&stop_requested); ++w) {
                usleep(50000);
                now_size = file_size_of(path);
                downloading = is_downloading(path);
                if (now_size > opened_size + 32768 || !downloading)
                    break;
            }
        }
        if (now_size > opened_size && decoder->seek && !atomic_load(&stop_requested) && ++eof_reopens < 36) {
            continue;
        }
        if (audio_out_drain(output) != 0)
            audio_out_flush(output);
        break;
    }

    atomic_store(&seek_in_progress, false);
    mute_dac();
    audio_out_close(output);
    return final_state;
}

static void *player_loop(void *arg)
{
    (void)arg;
    decoder_api decoder = {0};
    bool decoder_ok = load_decoder(&decoder);
    if (decoder_ok)
        decoder.init();

    int last_dac_rate = 48000;
    uint32_t handled_gen = 0;

    for (;;) {
        char path[256];
        int fallback_sec = 0;
        uint32_t my_gen = 0;

        pthread_mutex_lock(&cmd_lock);
        while (!quit_requested && !has_pending_play)
            pthread_cond_wait(&cmd_cond, &cmd_lock);
        if (quit_requested) {
            pthread_mutex_unlock(&cmd_lock);
            break;
        }
        snprintf(path, sizeof(path), "%s", pending_path);
        fallback_sec = pending_fallback_sec;
        my_gen = pending_gen;
        has_pending_play = false;
        atomic_store(&stop_requested, false);
        atomic_store(&seek_requested_ms, -1);
        pthread_mutex_unlock(&cmd_lock);

        handled_gen = my_gen;
        player_state_t res;
        if (decoder_ok) {
            res = play_track(&decoder, path, fallback_sec, &last_dac_rate);
        } else {
            set_player_error("Decoder error", "audio decoder library failed to load");
            res = PLAYER_ERROR;
        }

        pthread_mutex_lock(&cmd_lock);
        bool superseded = (pending_gen != handled_gen) || has_pending_play || quit_requested;
        pthread_mutex_unlock(&cmd_lock);
        if (!superseded)
            atomic_store(&current_state, atomic_load(&stop_requested) ? PLAYER_IDLE : res);
    }

    if (decoder_ok)
        decoder.shutdown();
    if (decoder.library)
        dlclose(decoder.library);
    return NULL;
}

bool player_init(disc_hw_audio *hw, unsigned int initial_volume)
{
    pthread_mutex_lock(&dac_lock);
    hw_audio = hw;
    if (initial_volume > 100U)
        initial_volume = 100U;
    atomic_store(&current_volume, initial_volume);
    int rc = apply_volume_locked(initial_volume);
    pthread_mutex_unlock(&dac_lock);

    pthread_mutex_lock(&cmd_lock);
    quit_requested = false;
    has_pending_play = false;
    if (!worker_started && pthread_create(&worker, NULL, player_loop, NULL) == 0)
        worker_started = true;
    pthread_mutex_unlock(&cmd_lock);

    return rc == 0 && worker_started;
}

void player_shutdown(void)
{
    pthread_mutex_lock(&cmd_lock);
    quit_requested = true;
    has_pending_play = false;
    atomic_store(&stop_requested, true);
    atomic_store(&pause_requested, false);
    pthread_cond_signal(&cmd_cond);
    bool joined = worker_started;
    worker_started = false;
    pthread_mutex_unlock(&cmd_lock);

    if (joined)
        pthread_join(worker, NULL);

    pthread_mutex_lock(&dac_lock);
    hw_audio = NULL;
    pthread_mutex_unlock(&dac_lock);
    atomic_store(&current_state, PLAYER_IDLE);
}

int player_play_file(const char *path, int fallback_duration_sec)
{
    if (!path || !path[0])
        return -EINVAL;

    pthread_mutex_lock(&cmd_lock);
    snprintf(pending_path, sizeof(pending_path), "%s", path);
    pending_fallback_sec = fallback_duration_sec;
    pending_gen++;
    has_pending_play = true;
    atomic_store(&stop_requested, true);
    atomic_store(&pause_requested, false);
    atomic_store(&seek_requested_ms, -1);
    atomic_store(&seek_in_progress, false);
    atomic_store(&current_elapsed_ms, 0U);
    atomic_store(&current_duration_ms, 0U);
    atomic_store(&current_state, PLAYER_LOADING);
    pthread_cond_signal(&cmd_cond);
    pthread_mutex_unlock(&cmd_lock);
    return 0;
}

void player_toggle_pause(void)
{
    player_state_t st = (player_state_t)atomic_load(&current_state);
    if (st == PLAYER_PLAYING || st == PLAYER_LOADING) {
        atomic_store(&pause_requested, !atomic_load(&pause_requested));
    } else if (st == PLAYER_PAUSED) {
        atomic_store(&pause_requested, false);
    }
}

void player_seek_ms(uint32_t target_ms)
{
    player_state_t st = (player_state_t)atomic_load(&current_state);
    if (st == PLAYER_PLAYING || st == PLAYER_PAUSED || st == PLAYER_LOADING) {
        uint32_t dur = atomic_load(&current_duration_ms);
        if (dur > 500U && target_ms >= dur)
            target_ms = dur - 500U;
        if (target_ms > (uint32_t)INT_MAX)
            target_ms = (uint32_t)INT_MAX;
        atomic_store(&seek_requested_ms, (int)target_ms);
    }
}

bool player_is_seeking(void)
{
    return atomic_load(&seek_requested_ms) >= 0 || atomic_load(&seek_in_progress);
}

void player_stop(void)
{
    pthread_mutex_lock(&cmd_lock);
    has_pending_play = false;
    pending_gen++;
    atomic_store(&stop_requested, true);
    atomic_store(&pause_requested, false);
    atomic_store(&seek_requested_ms, -1);
    atomic_store(&seek_in_progress, false);
    pthread_cond_signal(&cmd_cond);
    pthread_mutex_unlock(&cmd_lock);
    atomic_store(&current_elapsed_ms, 0U);
    atomic_store(&current_duration_ms, 0U);
    atomic_store(&current_state, PLAYER_IDLE);
}

int player_set_volume(unsigned int volume_percent)
{
    if (volume_percent > 100U)
        volume_percent = 100U;
    atomic_store(&current_volume, volume_percent);
    pthread_mutex_lock(&dac_lock);
    int rc = apply_volume_locked(volume_percent);
    pthread_mutex_unlock(&dac_lock);
    return rc;
}

unsigned int player_get_volume(void)
{
    return atomic_load(&current_volume);
}

player_state_t player_get_state(uint32_t *elapsed_ms, uint32_t *duration_ms, int *sample_rate)
{
    if (elapsed_ms)
        *elapsed_ms = atomic_load(&current_elapsed_ms);
    if (duration_ms)
        *duration_ms = atomic_load(&current_duration_ms);
    if (sample_rate)
        *sample_rate = atomic_load(&current_rate);
    return (player_state_t)atomic_load(&current_state);
}

const char *player_get_last_error(void)
{
    static _Thread_local char snap[64];
    pthread_mutex_lock(&err_lock);
    snprintf(snap, sizeof(snap), "%s", last_player_err[0] ? last_player_err : "DAC error");
    pthread_mutex_unlock(&err_lock);
    return snap;
}
