#ifndef BITDISC_AUDIO_OUT_H
#define BITDISC_AUDIO_OUT_H

#include <stdint.h>

typedef struct audio_out audio_out;

audio_out *audio_out_open(unsigned int rate);
int audio_out_write(audio_out *out, const int32_t *frames, unsigned int count);
void audio_out_pause(audio_out *out);
void audio_out_flush(audio_out *out);
int audio_out_drain(audio_out *out);
void audio_out_close(audio_out *out);

#endif
