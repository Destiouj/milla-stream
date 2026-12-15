/* Pure-C fixed-point AAC-LC / HE-AAC decoder wrapper (FAAD2) for Recordilla. */
#include "aud_dec.h"

#include "core/core.h"
#include "neaacdec.h"
#include "opus.h"

#include <string.h>

struct AudDec {
    NeAACDecHandle h;
    OpusDecoder *opus;
    uint32_t sample_rate;
    int channels;
};

AudDec *aud_dec_open(const uint8_t *asc, size_t asc_len)
{
    if (!asc || asc_len < 2)
        return NULL;

    NeAACDecHandle h = NeAACDecOpen();
    if (!h)
        return NULL;

    NeAACDecConfigurationPtr cfg = NeAACDecGetCurrentConfiguration(h);
    if (cfg) {
        cfg->outputFormat = FAAD_FMT_16BIT;
        cfg->downMatrix = 1;
        cfg->dontUpSampleImplicitSBR = 0;
        NeAACDecSetConfiguration(h, cfg);
    }

    unsigned long rate = 0;
    unsigned char ch = 0;
    /* NeAACDecInit2 expects a mutable pointer */
    uint8_t tmp[64];
    size_t cpy = asc_len > sizeof(tmp) ? sizeof(tmp) : asc_len;
    memcpy(tmp, asc, cpy);

    if (NeAACDecInit2(h, tmp, (unsigned long)cpy, &rate, &ch) < 0 || rate == 0 || ch == 0) {
        NeAACDecClose(h);
        return NULL;
    }

    AudDec *ad = au_calloc(sizeof *ad);
    ad->h = h;
    ad->sample_rate = (uint32_t)rate;
    ad->channels = (int)ch;
    return ad;
}

AudDec *aud_dec_open_opus(int channels, uint32_t sample_rate)
{
    if (channels <= 0 || channels > 2)
        channels = 2;
    if (sample_rate == 0)
        sample_rate = 48000u;
    int err = OPUS_OK;
    OpusDecoder *od = opus_decoder_create((opus_int32)sample_rate, channels, &err);
    if (!od || err != OPUS_OK) {
        if (od)
            opus_decoder_destroy(od);
        return NULL;
    }
    AudDec *ad = au_calloc(sizeof *ad);
    ad->opus = od;
    ad->sample_rate = sample_rate;
    ad->channels = channels;
    return ad;
}

void aud_dec_close(AudDec *ad)
{
    if (!ad)
        return;
    if (ad->h)
        NeAACDecClose(ad->h);
    if (ad->opus)
        opus_decoder_destroy(ad->opus);
    au_free(ad);
}

void aud_dec_reset(AudDec *ad)
{
    if (!ad)
        return;
    if (ad->h)
        NeAACDecPostSeekReset(ad->h, -1);
    if (ad->opus)
        opus_decoder_ctl(ad->opus, OPUS_RESET_STATE);
}

uint32_t aud_dec_sample_rate(const AudDec *ad) { return ad ? ad->sample_rate : 0; }
int aud_dec_channels(const AudDec *ad) { return ad ? ad->channels : 0; }

int aud_dec_decode(AudDec *ad, const uint8_t *sample, size_t sample_len, int16_t *out_stereo_pcm, int max_frames)
{
    if (!ad || !sample || sample_len == 0 || !out_stereo_pcm || max_frames <= 0)
        return 0;

    if (ad->opus) {
        int frames = opus_decode(ad->opus, sample, (opus_int32)sample_len, out_stereo_pcm, max_frames, 0);
        if (frames <= 0)
            return 0;
        if (ad->channels == 1) {
            for (int i = frames - 1; i >= 0; i--) {
                int16_t s = out_stereo_pcm[i];
                out_stereo_pcm[i * 2] = s;
                out_stereo_pcm[i * 2 + 1] = s;
            }
        }
        return frames;
    }

    if (!ad->h)
        return 0;

    NeAACDecFrameInfo info;
    memset(&info, 0, sizeof info);
    void *pcm = NeAACDecDecode(ad->h, &info, (unsigned char *)sample, (unsigned long)sample_len);
    if (info.error != 0 || !pcm || info.samples == 0 || info.channels == 0)
        return 0;

    if (info.samplerate > 0)
        ad->sample_rate = (uint32_t)info.samplerate;

    int ch = (int)info.channels;
    int frames = (int)(info.samples / (unsigned long)ch);
    if (frames > max_frames)
        frames = max_frames;

    const int16_t *src = (const int16_t *)pcm;
    if (ch == 2) {
        memcpy(out_stereo_pcm, src, (size_t)frames * 2u * sizeof(int16_t));
    } else if (ch == 1) {
        for (int i = 0; i < frames; i++) {
            int16_t s = src[i];
            out_stereo_pcm[i * 2] = s;
            out_stereo_pcm[i * 2 + 1] = s;
        }
    } else {
        /* Downmix multi-channel (take first 2 channels) */
        for (int i = 0; i < frames; i++) {
            out_stereo_pcm[i * 2] = src[i * ch];
            out_stereo_pcm[i * 2 + 1] = src[i * ch + 1];
        }
    }
    return frames;
}
