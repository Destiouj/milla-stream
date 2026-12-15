/* Native H.264 decoder for Recordilla (Zero QuickTime 6).
 *
 * Dual backend:
 *   1. AVCDecLib (Mac OS 9 CFM shared library in Extensions, if installed):
 *      Baseline, Main & High profile H.264 with AltiVec on G4 and adaptive
 *      skip levels on G3.
 *   2. Built-in h264bsd (compiled directly into Recordilla):
 *      Baseline profile H.264 with zero external extensions required. */
#ifndef RECORDILLA_VID_DEC_H
#define RECORDILLA_VID_DEC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct VidFrame {
    const uint8_t *y;
    const uint8_t *u;
    const uint8_t *v;
    int y_stride;
    int uv_stride;
    int width;
    int height;
} VidFrame;

typedef struct VidDec VidDec;

/* Probes optional AVCDecLib on Mac OS 9 (call once at app startup). */
void vid_dec_global_init(void);
bool vid_dec_has_avcdeclib(void);
bool vid_dec_has_altivec(void);

/* Opens a decoder instance from an MP4 'avcC' payload. */
VidDec *vid_dec_open(const uint8_t *avcC, size_t avcC_len);
void vid_dec_close(VidDec *vd);

/* Resets decoder state for seeking (next sample must be an IDR keyframe). */
void vid_dec_reset(VidDec *vd);

/* Adaptive G3/slow-CPU speed hint (AVCDecLib only):
 * skip_loop: 0=normal, 1=skip non-ref deblock, 2=skip all deblock
 * skip_frame: 0=normal, 1=drop non-ref B-frames */
void vid_dec_set_skip(VidDec *vd, int skip_loop, int skip_frame);

/* Feeds one length-prefixed MP4 H.264 sample.
 * Returns 1 if *out_frame was populated with a decoded YUV420 picture,
 * 0 if decoder buffered the frame (e.g. B-frame reorder), <0 on error. */
int vid_dec_decode(VidDec *vd, const uint8_t *sample, size_t sample_len, VidFrame *out_frame);

const char *vid_dec_backend_name(const VidDec *vd);

#endif
