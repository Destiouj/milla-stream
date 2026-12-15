/* Minimal streaming WebM/EBML audio demuxer for Opus ('A_OPUS'). */
#include "webm_demux.h"

#include "core/core.h"

#include <string.h>

enum {
    kEbmlID = 0x1A45DFA3u,
    kSegID = 0x18538067u,
    kInfoID = 0x1549A966u,
    kTracksID = 0x1654AE6Bu,
    kCuesID = 0x1C53BB6Bu,
    kClusterID = 0x1F43B675u,

    kTimecodeScaleID = 0x2AD7B1u,
    kDurationID = 0x4489u,
    kTrackEntryID = 0xAEu,
    kTrackNumberID = 0xD7u,
    kTrackTypeID = 0x83u,
    kCodecID = 0x86u,
    kAudioID = 0xE1u,
    kSamplingFreqID = 0xB5u,
    kChannelsID = 0x9Fu,

    kCuePointID = 0xBBu,
    kCueTimeID = 0xB3u,
    kCueTrackPosID = 0xB7u,
    kCueClusterPosID = 0xF1u,

    kTimecodeID = 0xE7u,
    kSimpleBlockID = 0xA3u,
    kBlockGroupID = 0xA0u,
    kBlockID = 0xA1u
};

bool webm_is_ebml(const uint8_t *buf, size_t len)
{
    return buf && len >= 4 && buf[0] == 0x1A && buf[1] == 0x45 && buf[2] == 0xDF && buf[3] == 0xA3;
}

static bool read_id(const uint8_t *b, size_t pos, size_t end, uint32_t *out_id, size_t *out_len)
{
    if (pos >= end || b[pos] == 0)
        return false;
    uint8_t first = b[pos];
    size_t n = 1;
    uint8_t mask = 0x80u;
    while (n <= 4 && (first & mask) == 0) {
        mask >>= 1;
        n++;
    }
    if (n > 4 || pos + n > end)
        return false;
    uint32_t id = 0;
    for (size_t i = 0; i < n; i++)
        id = (id << 8) | b[pos + i];
    *out_id = id;
    *out_len = n;
    return true;
}

static bool read_vint(const uint8_t *b, size_t pos, size_t end, uint64_t *out_val, size_t *out_len, bool *out_unk)
{
    if (pos >= end || b[pos] == 0)
        return false;
    uint8_t first = b[pos];
    size_t n = 1;
    uint8_t mask = 0x80u;
    while (n <= 8 && (first & mask) == 0) {
        mask >>= 1;
        n++;
    }
    if (n > 8 || pos + n > end)
        return false;
    uint64_t val = (uint64_t)(first & (uint8_t)(mask - 1u));
    uint64_t all_ones = (uint64_t)(mask - 1u);
    for (size_t i = 1; i < n; i++) {
        val = (val << 8) | b[pos + i];
        all_ones = (all_ones << 8) | 0xFFu;
    }
    if (out_unk)
        *out_unk = (val == all_ones);
    *out_val = val;
    *out_len = n;
    return true;
}

static uint64_t read_uint(const uint8_t *b, size_t len)
{
    uint64_t v = 0;
    for (size_t i = 0; i < len && i < 8; i++)
        v = (v << 8) | b[i];
    return v;
}

static double read_float_be(const uint8_t *b, size_t len)
{
    if (len == 4) {
        uint32_t u = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3];
        float f = 0.0f;
        memcpy(&f, &u, sizeof f);
        return (double)f;
    }
    if (len == 8) {
        uint64_t u = ((uint64_t)b[0] << 56) | ((uint64_t)b[1] << 48) | ((uint64_t)b[2] << 40) |
                     ((uint64_t)b[3] << 32) | ((uint64_t)b[4] << 24) | ((uint64_t)b[5] << 16) |
                     ((uint64_t)b[6] << 8) | b[7];
        double d = 0.0;
        memcpy(&d, &u, sizeof d);
        return d;
    }
    return 0.0;
}

static uint32_t scale_tc_ms(const WebmDemux *w, uint64_t tc)
{
    uint64_t scale = w->timecode_scale_ns ? w->timecode_scale_ns : 1000000ULL;
    return (uint32_t)((tc * scale) / 1000000ULL);
}

static void parse_info(WebmDemux *w, const uint8_t *b, size_t pos, size_t end)
{
    double raw_dur = 0.0;
    while (pos < end) {
        uint32_t id = 0;
        uint64_t sz = 0;
        size_t idl = 0, szl = 0;
        if (!read_id(b, pos, end, &id, &idl) || !read_vint(b, pos + idl, end, &sz, &szl, NULL))
            break;
        size_t hdr = idl + szl;
        if (sz > end - (pos + hdr))
            break;
        const uint8_t *v = b + pos + hdr;
        if (id == kTimecodeScaleID)
            w->timecode_scale_ns = read_uint(v, (size_t)sz);
        else if (id == kDurationID)
            raw_dur = read_float_be(v, (size_t)sz);
        pos += hdr + (size_t)sz;
    }
    if (raw_dur > 0.0)
        w->duration_ms = (uint32_t)(raw_dur * ((double)(w->timecode_scale_ns ? w->timecode_scale_ns : 1000000ULL) / 1000000.0));
}

static void parse_tracks(WebmDemux *w, const uint8_t *b, size_t pos, size_t end)
{
    while (pos < end) {
        uint32_t id = 0;
        uint64_t sz = 0;
        size_t idl = 0, szl = 0;
        if (!read_id(b, pos, end, &id, &idl) || !read_vint(b, pos + idl, end, &sz, &szl, NULL))
            break;
        size_t hdr = idl + szl;
        if (sz > end - (pos + hdr))
            break;
        if (id == kTrackEntryID) {
            uint32_t tnum = 0;
            uint64_t ttype = 0;
            int ch = 2;
            uint32_t sr = 48000;
            bool is_opus = false;
            size_t p = pos + hdr, te = pos + hdr + (size_t)sz;
            while (p < te) {
                uint32_t sid = 0;
                uint64_t ssz = 0;
                size_t sidl = 0, sszl = 0;
                if (!read_id(b, p, te, &sid, &sidl) || !read_vint(b, p + sidl, te, &ssz, &sszl, NULL))
                    break;
                size_t sh = sidl + sszl;
                if (ssz > te - (p + sh))
                    break;
                const uint8_t *sv = b + p + sh;
                if (sid == kTrackNumberID)
                    tnum = (uint32_t)read_uint(sv, (size_t)ssz);
                else if (sid == kTrackTypeID)
                    ttype = read_uint(sv, (size_t)ssz);
                else if (sid == kCodecID && ssz == 6 && memcmp(sv, "A_OPUS", 6) == 0)
                    is_opus = true;
                else if (sid == kAudioID) {
                    size_t ap = p + sh, ae = ap + (size_t)ssz;
                    while (ap < ae) {
                        uint32_t aid = 0;
                        uint64_t asz = 0;
                        size_t aidl = 0, aszl = 0;
                        if (!read_id(b, ap, ae, &aid, &aidl) || !read_vint(b, ap + aidl, ae, &asz, &aszl, NULL))
                            break;
                        size_t ah = aidl + aszl;
                        if (asz > ae - (ap + ah))
                            break;
                        if (aid == kChannelsID)
                            ch = (int)read_uint(b + ap + ah, (size_t)asz);
                        else if (aid == kSamplingFreqID) {
                            double f = read_float_be(b + ap + ah, (size_t)asz);
                            if (f > 0.0)
                                sr = (uint32_t)f;
                        }
                        ap += ah + (size_t)asz;
                    }
                }
                p += sh + (size_t)ssz;
            }
            if ((is_opus || ttype == 2) && tnum > 0 && w->audio_track_num == 0) {
                w->audio_track_num = tnum;
                w->channels = ch > 0 ? ch : 2;
                w->sample_rate = sr ? sr : 48000u;
            }
        }
        pos += hdr + (size_t)sz;
    }
}

static void parse_cues(WebmDemux *w, const uint8_t *b, size_t pos, size_t end)
{
    while (pos < end) {
        uint32_t id = 0;
        uint64_t sz = 0;
        size_t idl = 0, szl = 0;
        if (!read_id(b, pos, end, &id, &idl) || !read_vint(b, pos + idl, end, &sz, &szl, NULL))
            break;
        size_t hdr = idl + szl;
        if (sz > end - (pos + hdr))
            break;
        if (id == kCuePointID && w->cue_count < WEBM_MAX_CUES) {
            uint64_t ctime = 0, cpos = 0;
            bool have_pos = false;
            size_t p = pos + hdr, ce = pos + hdr + (size_t)sz;
            while (p < ce) {
                uint32_t sid = 0;
                uint64_t ssz = 0;
                size_t sidl = 0, sszl = 0;
                if (!read_id(b, p, ce, &sid, &sidl) || !read_vint(b, p + sidl, ce, &ssz, &sszl, NULL))
                    break;
                size_t sh = sidl + sszl;
                if (ssz > ce - (p + sh))
                    break;
                if (sid == kCueTimeID)
                    ctime = read_uint(b + p + sh, (size_t)ssz);
                else if (sid == kCueTrackPosID) {
                    size_t tp = p + sh, te = tp + (size_t)ssz;
                    while (tp < te) {
                        uint32_t tid = 0;
                        uint64_t tsz = 0;
                        size_t tidl = 0, tszl = 0;
                        if (!read_id(b, tp, te, &tid, &tidl) || !read_vint(b, tp + tidl, te, &tsz, &tszl, NULL))
                            break;
                        size_t th = tidl + tszl;
                        if (tsz > te - (tp + th))
                            break;
                        if (tid == kCueClusterPosID) {
                            cpos = read_uint(b + tp + th, (size_t)tsz);
                            have_pos = true;
                        }
                        tp += th + (size_t)tsz;
                    }
                }
                p += sh + (size_t)ssz;
            }
            if (have_pos) {
                if (!w->cues)
                    w->cues = au_calloc(WEBM_MAX_CUES * sizeof(WebmCue));
                w->cues[w->cue_count].time_ms = scale_tc_ms(w, ctime);
                w->cues[w->cue_count].offset = w->segment_data_off + cpos;
                w->cue_count++;
            }
        }
        pos += hdr + (size_t)sz;
    }
}

bool webm_demux_parse_header(WebmDemux *w, const uint8_t *buf, size_t len)
{
    if (!w || !webm_is_ebml(buf, len))
        return false;
    webm_demux_free(w);
    w->timecode_scale_ns = 1000000ULL;
    w->channels = 2;
    w->sample_rate = 48000u;

    size_t pos = 0;
    while (pos < len) {
        uint32_t id = 0;
        uint64_t sz = 0;
        size_t idl = 0, szl = 0;
        bool unk = false;
        if (!read_id(buf, pos, len, &id, &idl) || !read_vint(buf, pos + idl, len, &sz, &szl, &unk))
            break;
        size_t hdr = idl + szl;
        if (id == kEbmlID) {
            if (unk || sz > len - (pos + hdr))
                return false;
            pos += hdr + (size_t)sz;
            continue;
        }
        if (id == kSegID) {
            w->segment_data_off = pos + hdr;
            size_t seg_end = (!unk && sz <= len - (pos + hdr)) ? (pos + hdr + (size_t)sz) : len;
            size_t sp = pos + hdr;
            while (sp < seg_end) {
                uint32_t eid = 0;
                uint64_t esz = 0;
                size_t eidl = 0, eszl = 0;
                bool eunk = false;
                if (!read_id(buf, sp, seg_end, &eid, &eidl) ||
                    !read_vint(buf, sp + eidl, seg_end, &esz, &eszl, &eunk))
                    break;
                size_t eh = eidl + eszl;
                if (eid == kClusterID) {
                    w->first_cluster_off = sp;
                    w->cur_off = sp;
                    w->in_cluster = false;
                    break;
                }
                if (eunk || esz > seg_end - (sp + eh))
                    break;
                if (eid == kInfoID)
                    parse_info(w, buf, sp + eh, sp + eh + (size_t)esz);
                else if (eid == kTracksID)
                    parse_tracks(w, buf, sp + eh, sp + eh + (size_t)esz);
                else if (eid == kCuesID)
                    parse_cues(w, buf, sp + eh, sp + eh + (size_t)esz);
                sp += eh + (size_t)esz;
            }
            break;
        }
        if (unk || sz > len - (pos + hdr))
            break;
        pos += hdr + (size_t)sz;
    }

    w->ok = (w->audio_track_num > 0 && w->first_cluster_off > 0);
    return w->ok;
}

void webm_demux_free(WebmDemux *w)
{
    if (!w)
        return;
    au_free(w->cues);
    memset(w, 0, sizeof *w);
}

static bool find_next_cluster(WebmDemux *w, StreamBuf *sb)
{
    for (;;) {
        const uint8_t *ptr = NULL;
        size_t avail = stream_buf_buffered_ahead(sb, w->cur_off);
        if (avail < 4) {
            if (!stream_buf_peek(sb, w->cur_off, 4, &ptr))
                return false;
            avail = stream_buf_buffered_ahead(sb, w->cur_off);
        } else if (!stream_buf_peek(sb, w->cur_off, avail, &ptr)) {
            return false;
        }
        size_t lim = avail > 4096u ? 4096u : avail;
        for (size_t i = 0; i + 4 <= lim; i++) {
            if (ptr[i] == 0x1F && ptr[i + 1] == 0x43 && ptr[i + 2] == 0xB6 && ptr[i + 3] == 0x75) {
                w->cur_off += i;
                w->need_sync = false;
                w->in_cluster = false;
                return true;
            }
        }
        if (lim <= 3)
            return false;
        w->cur_off += lim - 3;
    }
}

int webm_demux_next_packet(WebmDemux *w, StreamBuf *sb, const uint8_t **out_pkt, size_t *out_size,
                           uint32_t *out_pts_ms)
{
    if (!w || !w->ok || !sb)
        return -1;
    if (w->need_sync && !find_next_cluster(w, sb))
        return stream_buf_eof(sb, w->cur_off) ? -1 : 0;

    for (int guard = 0; guard < 128; guard++) {
        if (w->in_cluster && w->cluster_end != UINT64_MAX && w->cur_off >= w->cluster_end)
            w->in_cluster = false;

        const uint8_t *hdr_ptr = NULL;
        if (!stream_buf_peek(sb, w->cur_off, 12, &hdr_ptr)) {
            /* Near EOF there may be < 12 bytes */
            size_t rem = stream_buf_buffered_ahead(sb, w->cur_off);
            if (rem < 3)
                return stream_buf_eof(sb, w->cur_off) ? -1 : 0;
            if (!stream_buf_peek(sb, w->cur_off, rem, &hdr_ptr))
                return -1;
            uint32_t id = 0;
            uint64_t sz = 0;
            size_t idl = 0, szl = 0;
            if (!read_id(hdr_ptr, 0, rem, &id, &idl) || !read_vint(hdr_ptr, idl, rem, &sz, &szl, NULL))
                return stream_buf_eof(sb, w->cur_off) ? -1 : 0;
            if (idl + szl + sz > rem)
                return stream_buf_eof(sb, w->cur_off) ? -1 : 0;
        }

        uint32_t id = 0;
        uint64_t sz = 0;
        size_t idl = 0, szl = 0;
        bool unk = false;
        size_t hdr_avail = stream_buf_buffered_ahead(sb, w->cur_off);
        if (hdr_avail > 16)
            hdr_avail = 16;
        if (!stream_buf_peek(sb, w->cur_off, hdr_avail, &hdr_ptr) ||
            !read_id(hdr_ptr, 0, hdr_avail, &id, &idl) ||
            !read_vint(hdr_ptr, idl, hdr_avail, &sz, &szl, &unk)) {
            return stream_buf_eof(sb, w->cur_off) ? -1 : 0;
        }
        size_t hdr = idl + szl;

        if (id == kClusterID) {
            w->in_cluster = true;
            w->cluster_end = unk ? UINT64_MAX : (w->cur_off + hdr + sz);
            w->cur_off += hdr;
            continue;
        }

        if (unk) {
            w->cur_off += hdr;
            continue;
        }

        if (id == kBlockGroupID) {
            /* Enter BlockGroup container to reach Block (0xA1) */
            w->cur_off += hdr;
            continue;
        }

        if (id != kTimecodeID && id != kSimpleBlockID && id != kBlockID) {
            w->cur_off += hdr + sz;
            continue;
        }

        if (sz > 512u * 1024u) {
            w->cur_off += hdr + sz;
            continue;
        }

        const uint8_t *elem = NULL;
        if (!stream_buf_peek(sb, w->cur_off, hdr + (size_t)sz, &elem))
            return stream_buf_eof(sb, w->cur_off) ? -1 : 0;
        const uint8_t *body = elem + hdr;
        size_t blen = (size_t)sz;
        w->cur_off += hdr + sz;

        if (id == kTimecodeID) {
            w->cluster_tc_ms = scale_tc_ms(w, read_uint(body, blen));
            continue;
        }

        /* SimpleBlock (0xA3) or Block (0xA1): TrackVINT + int16 rel_tc + flags + payload */
        uint64_t tnum = 0;
        size_t tl = 0;
        if (!read_vint(body, 0, blen, &tnum, &tl, NULL) || tl + 3 > blen)
            continue;
        if (tnum != w->audio_track_num)
            continue;

        int16_t rel_tc = (int16_t)(((uint16_t)body[tl] << 8) | body[tl + 1]);
        uint8_t flags = body[tl + 2];
        if (((flags >> 1) & 0x03u) != 0) {
            /* Laced blocks: skip lacing header (uncommon in YouTube Opus, safe fallback) */
            continue;
        }
        int64_t pts = (int64_t)w->cluster_tc_ms + (int64_t)scale_tc_ms(w, (uint64_t)(rel_tc < 0 ? 0 : rel_tc));
        if (rel_tc < 0) {
            int64_t neg = (int64_t)scale_tc_ms(w, (uint64_t)(-rel_tc));
            pts = (int64_t)w->cluster_tc_ms - neg;
            if (pts < 0)
                pts = 0;
        }
        w->last_pts_ms = (uint32_t)pts;
        *out_pkt = body + tl + 3;
        *out_size = blen - (tl + 3);
        *out_pts_ms = (uint32_t)pts;
        return 1;
    }
    return 0;
}

uint64_t webm_demux_seek_ms(WebmDemux *w, StreamBuf *sb, uint32_t target_ms, uint32_t *out_actual_ms)
{
    if (!w || !w->ok) {
        if (out_actual_ms)
            *out_actual_ms = 0;
        return 0;
    }
    if (w->cues && w->cue_count > 0) {
        uint32_t lo = 0, hi = w->cue_count - 1;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo + 1) / 2;
            if (w->cues[mid].time_ms <= target_ms)
                lo = mid;
            else
                hi = mid - 1;
        }
        w->cur_off = w->cues[lo].offset;
        w->in_cluster = false;
        w->need_sync = false;
        if (out_actual_ms)
            *out_actual_ms = w->cues[lo].time_ms;
        return w->cur_off;
    }

    uint64_t tot = sb ? stream_buf_total_len(sb) : 0;
    uint64_t off = w->first_cluster_off;
    if (tot > w->first_cluster_off && w->duration_ms > 0) {
        if (target_ms >= w->duration_ms)
            target_ms = w->duration_ms;
        uint32_t est_ms = target_ms > 10000u ? (target_ms - 10000u) : 0;
        off = w->first_cluster_off +
              ((uint64_t)(tot - w->first_cluster_off) * (uint64_t)est_ms) / (uint64_t)w->duration_ms;
    }
    w->cur_off = off;
    w->in_cluster = false;
    w->need_sync = (off > w->first_cluster_off);
    if (out_actual_ms)
        *out_actual_ms = target_ms;
    return off;
}
