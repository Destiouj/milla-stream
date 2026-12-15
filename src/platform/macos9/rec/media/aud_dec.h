/* Pure-C fixed-point AAC-LC / HE-AAC decoder wrapper (FAAD2) for Recordilla.
 * Zero QuickTime 6 dependency; outputs native-endian 16-bit interleaved stereo PCM. */
#ifndef RECORDILLA_AUD_DEC_H
#define RECORDILLA_AUD_DEC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct AudDec AudDec;

/* Opens an AAC decoder from an MP4 esds AudioSpecificConfig. */
AudDec *aud_dec_open(const uint8_t *asc, size_t asc_len);
/* Opens a fixed-point Opus decoder (libopus 1.5.2). */
AudDec *aud_dec_open_opus(int channels, uint32_t sample_rate);
void aud_dec_close(AudDec *ad);
void aud_dec_reset(AudDec *ad);

uint32_t aud_dec_sample_rate(const AudDec *ad);
int aud_dec_channels(const AudDec *ad);

/* Decodes one raw MP4 AAC sample into interleaved 16-bit stereo PCM (native endian).
 * Writes up to max_frames stereo sample frames into out_stereo_pcm (2 * max_frames int16_t).
 * Returns number of stereo frames written (>= 0), or -1 on fatal error. */
int aud_dec_decode(AudDec *ad, const uint8_t *sample, size_t sample_len, int16_t *out_stereo_pcm, int max_frames);

#endif
