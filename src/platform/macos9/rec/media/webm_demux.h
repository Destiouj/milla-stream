/* Minimal streaming WebM/EBML audio demuxer for Opus ('A_OPUS') on Mac OS 9.
 * Streams directly out of StreamBuf with zero full-file RAM buffering. */
#ifndef RECORDILLA_WEBM_DEMUX_H
#define RECORDILLA_WEBM_DEMUX_H

#include "media/stream_buf.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { WEBM_MAX_CUES = 512 };

typedef struct WebmCue {
    uint32_t time_ms;
    uint64_t offset;
} WebmCue;

typedef struct WebmDemux {
    bool ok;
    uint32_t duration_ms;
    uint64_t timecode_scale_ns; /* default 1000000 ns = 1 ms */
    uint64_t segment_data_off;
    uint64_t first_cluster_off;

    uint32_t audio_track_num;
    int channels;
    uint32_t sample_rate;

    WebmCue *cues;
    uint32_t cue_count;

    /* Streaming Cluster cursor */
    uint64_t cur_off;
    uint64_t cluster_end; /* UINT64_MAX if unknown-size cluster */
    uint32_t cluster_tc_ms;
    uint32_t last_pts_ms;
    bool in_cluster;
    bool need_sync; /* true right after proportional seek until 0x1F43B675 is found */
} WebmDemux;

bool webm_is_ebml(const uint8_t *buf, size_t len);

/* Parses EBML + Segment Info + Tracks (+ Cues if before Cluster) from an init
 * buffer. Returns true once Tracks + first Cluster offset are found. */
bool webm_demux_parse_header(WebmDemux *w, const uint8_t *buf, size_t len);
void webm_demux_free(WebmDemux *w);

/* Reads the next audio Opus packet from StreamBuf.
 * Returns 1 with packet pointer/size/pts_ms, 0 if waiting for more stream data,
 * or -1 on EOF. */
int webm_demux_next_packet(WebmDemux *w, StreamBuf *sb, const uint8_t **out_pkt, size_t *out_size,
                           uint32_t *out_pts_ms);

/* Seeks to target_ms using Cues (or proportional cluster sync). Returns the
 * byte offset to seek StreamBuf to, and updates *out_actual_ms. */
uint64_t webm_demux_seek_ms(WebmDemux *w, StreamBuf *sb, uint32_t target_ms, uint32_t *out_actual_ms);

#endif
