/* Recordilla native streaming MP4 / M4A / DASH demuxer.
 *
 * Parses standard progressive MP4/MOV 'moov' boxes (stsz, stsc, stco/co64,
 * stts, ctts, stss, avcC, esds AudioSpecificConfig) AND fragmented DASH
 * streams (init moov + sidx segment index + per-fragment moof/traf/trun).
 * Zero QuickTime dependency; 100% portable C99. */
#ifndef RECORDILLA_MP4_DEMUX_H
#define RECORDILLA_MP4_DEMUX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct Mp4Sample {
    uint64_t offset; /* absolute byte offset in stream */
    uint32_t size;   /* sample byte size */
    uint32_t dts_ms; /* decode timestamp in ms */
    uint32_t pts_ms; /* presentation timestamp in ms */
    uint32_t dur_ms; /* duration in ms */
    uint8_t is_key;  /* 1 if sync/keyframe */
} Mp4Sample;

typedef struct Mp4Track {
    bool present;
    bool is_video;
    bool is_audio;
    uint32_t track_id;
    uint32_t timescale;
    uint32_t duration_ms;

    /* Video (avc1) */
    int width;
    int height;
    uint8_t *avcC;
    size_t avcC_len;

    /* Audio (mp4a) */
    uint32_t sample_rate;
    uint16_t channels;
    uint8_t *asc; /* AudioSpecificConfig from esds */
    size_t asc_len;

    /* DASH trex defaults */
    uint32_t trex_dur;
    uint32_t trex_size;
    uint32_t trex_flags;

    /* Sample table (full progressive track, or currently loaded DASH fragment) */
    Mp4Sample *samples;
    uint32_t sample_count;
    uint32_t sample_cap;
} Mp4Track;

typedef struct DashSegEntry {
    uint64_t offset; /* absolute byte offset of moof+mdat segment */
    uint32_t size;   /* total byte length of segment */
    uint32_t start_ms;
    uint32_t dur_ms;
} DashSegEntry;

typedef struct Mp4Demux {
    bool ok;
    bool fragmented; /* true when moov contains mvex (DASH) */
    uint32_t mvhd_timescale;
    uint32_t duration_ms;
    Mp4Track video;
    Mp4Track audio;

    DashSegEntry *sidx_segs;
    uint32_t sidx_count;
    uint64_t init_end;
    char error[128];
} Mp4Demux;

void mp4_demux_init(Mp4Demux *d);
void mp4_demux_free(Mp4Demux *d);

/* Top-level MP4 box probe helper: given bytes starting at file_offset, locates
 * 'moov' (if present) or reports next byte offset to jump to.
 * Returns: 1 = found moov ([*moov_off, *moov_off + *moov_size)),
 *          0 = need more bytes at current offset,
 *          2 = skip/seek to *next_off (e.g. skip huge mdat before moov),
 *         -1 = invalid MP4 / error. */
int mp4_probe_find_moov(const uint8_t *buf, size_t len, uint64_t file_offset, uint64_t *moov_off, uint64_t *moov_size,
                        uint64_t *next_off);

/* Parses a complete 'moov' box (including its 8-byte header). */
bool mp4_demux_parse_moov(Mp4Demux *d, const uint8_t *moov_box, size_t moov_len);

/* Parses an init buffer (typically first 16-32 KB of a DASH MP4/M4A stream)
 * containing ftyp + moov + sidx. Populates tracks + sidx_segs[]. */
bool mp4_demux_parse_dash_init(Mp4Demux *d, const uint8_t *buf, size_t len);

/* Parses one DASH fragment (moof + mdat) starting at seg_file_offset, replacing
 * the target track's samples[] with the fragment's samples. */
bool mp4_demux_parse_moof(Mp4Demux *d, bool for_video, const uint8_t *seg_buf, size_t seg_len, uint64_t seg_file_offset,
                          uint32_t seg_start_ms);

/* Binary-search seek helpers. */
uint32_t mp4_track_find_keyframe(const Mp4Track *tr, uint32_t target_ms);
uint32_t mp4_track_find_nearest_keyframe(const Mp4Track *tr, uint32_t target_ms);
uint32_t mp4_track_find_sample_at_ms(const Mp4Track *tr, uint32_t target_ms);
int mp4_demux_find_sidx_at_ms(const Mp4Demux *d, uint32_t target_ms);
int mp4_demux_find_nearest_sidx(const Mp4Demux *d, uint32_t target_ms);

#endif
