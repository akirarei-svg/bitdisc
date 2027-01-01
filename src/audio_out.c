#include "audio_out.h"
#include "disc_hw.h"

#include <asoundlib.h>
#include <errno.h>
#include <stdbool.h>
#include <sound/asound.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define AUDIO_CHANNELS 2U

struct audio_out {
    struct pcm *local;
    unsigned int rate;
};

static struct pcm *open_pcm_device(unsigned int rate)
{
    /* Match Rimakata's proven Snowsky Disc PCM shapes: 500ms buffer (20ms x 25, start 80ms) first. */
    static const struct {
        unsigned int per_sec;
        unsigned int count;
        unsigned int start_periods;
    } shapes[] = {
        {50U, 25U, 4U},
        {10U,  4U, 1U},
        {50U,  4U, 1U},
    };
    struct pcm *last_pcm = NULL;
    for (unsigned int i = 0; i < 3U; ++i) {
        unsigned int period = rate / shapes[i].per_sec;
        if (period == 0U)
            period = 256U;
        struct pcm_config config = {
            .channels = AUDIO_CHANNELS,
            .rate = rate,
            .period_size = period,
            .period_count = shapes[i].count,
            .format = PCM_FORMAT_S32_LE,
            .start_threshold = period * shapes[i].start_periods,
        };
        struct pcm *pcm = pcm_open(DISC_HW_PCM_CARD, DISC_HW_PCM_DEVICE, PCM_OUT, &config);
        if (pcm && pcm_is_ready(pcm))
            return pcm;
        if (pcm) {
            if (last_pcm)
                pcm_close(last_pcm);
            last_pcm = pcm;
        }
    }
    fprintf(stderr, "Open hw:%u,%u at %u Hz failed: %s\n",
            DISC_HW_PCM_CARD, DISC_HW_PCM_DEVICE, rate,
            last_pcm ? pcm_get_error(last_pcm) : "out of memory");
    if (last_pcm)
        pcm_close(last_pcm);
    return NULL;
}

static void close_pcm_handle(audio_out *out)
{
    if (out && out->local) {
        pcm_close(out->local);
        out->local = NULL;
    }
}

static bool reopen_pcm(audio_out *out)
{
    if (!out)
        return false;
    close_pcm_handle(out);
    out->local = open_pcm_device(out->rate);
    return out->local != NULL;
}

audio_out *audio_out_open(unsigned int rate)
{
    struct pcm *pcm = open_pcm_device(rate);
    if (!pcm)
        return NULL;

    audio_out *out = calloc(1, sizeof(*out));
    if (!out) {
        pcm_close(pcm);
        return NULL;
    }
    out->local = pcm;
    out->rate = rate;
    return out;
}

int audio_out_write(audio_out *out, const int32_t *frames, unsigned int count)
{
    if (!out)
        return -1;
    if (!out->local && !reopen_pcm(out))
        return -1;

    int reopen_tries = 0;
    while (count > 0) {
        int written = pcm_writei(out->local, frames, count);
        if (written < 0) {
            /* Never call pcm_stop()+pcm_prepare() on Snowsky Disc: stopped PCM silently eats writes. */
            if (reopen_tries++ < 2) {
                usleep(5000);
                if (reopen_pcm(out))
                    continue;
            }
            fprintf(stderr, "PCM write failed: %s\n",
                    out->local ? pcm_get_error(out->local) : "reopen failed");
            return -1;
        }
        /* tinyalsa 1.1.1 on Snowsky Disc returns 0 when the first blocking write took everything. */
        unsigned int took = (written == 0) ? count : (unsigned int)written;
        if (took > count)
            return -1;
        frames += took * AUDIO_CHANNELS;
        count -= took;
    }
    return 0;
}

void audio_out_pause(audio_out *out)
{
    /* Close handle cleanly (matching Rimakata): avoids wedged tinyalsa 1.1.1 DMA state on resume. */
    close_pcm_handle(out);
}

void audio_out_flush(audio_out *out)
{
    /* Close handle cleanly so next write after seek opens a fresh PCM stream without XRUN. */
    close_pcm_handle(out);
}

int audio_out_drain(audio_out *out)
{
    if (!out || !out->local)
        return -1;
    int fd = pcm_get_file_descriptor(out->local);
    if (fd < 0) {
        close_pcm_handle(out);
        return -1;
    }
    int result;
    do {
        result = ioctl(fd, SNDRV_PCM_IOCTL_DRAIN);
    } while (result < 0 && errno == EINTR);
    if (result < 0) {
        perror("PCM drain");
        close_pcm_handle(out);
        return -1;
    }
    close_pcm_handle(out);
    return 0;
}

void audio_out_close(audio_out *out)
{
    if (!out)
        return;
    if (out->local)
        pcm_close(out->local);
    free(out);
}
