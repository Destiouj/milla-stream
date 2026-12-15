/* Recordilla native streaming MP4 / M4A / DASH demuxer. */
#include "mp4_demux.h"

#include "core/core.h"

#include <stdio.h>
#include <string.h>

enum {
    kMaxSamples = 360000u, /* ~200 min at 30 fps */
    kMaxSidxSegs = 8192u
};

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }

static uint32_t rd32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint64_t rd64(const uint8_t *p) { return ((uint64_t)rd32(p) << 32) | (uint64_t)rd32(p + 4); }

static bool is_box(const uint8_t *p, const char t[4]) { return memcmp(p, t, 4) == 0; }

static bool read_box(const uint8_t *b, size_t off, size_t end, size_t *hdr_len, size_t *box_len)
{
    if (off + 8 > end)
        return false;
    uint32_t sz = rd32(b + off);
    size_t h = 8;
    uint64_t n = sz;
    if (sz == 1) {
        if (off + 16 > end)
            return false;
        h = 16;
        n = rd64(b + off + 8);
    } else if (sz == 0) {
        n = (uint64_t)(end - off);
    }
    if (n < h || n > (uint64_t)(end - off))
        return false;
    *hdr_len = h;
    *box_len = (size_t)n;
    return true;
}

static uint32_t ticks_to_ms(uint64_t ticks, uint32_t ts)
{
    if (ts == 0)
        return 0;
    uint64_t ms = (ticks * 1000ULL) / (uint64_t)ts;
    return ms > 0xFFFFFFFFULL ? 0xFFFFFFFFu : (uint32_t)ms;
}

static void free_track(Mp4Track *tr)
{
    au_free(tr->avcC);
    au_free(tr->asc);
    au_free(tr->samples);
    memset(tr, 0, sizeof *tr);
}

void mp4_demux_init(Mp4Demux *d)
{
    if (d)
        memset(d, 0, sizeof *d);
}

void mp4_demux_free(Mp4Demux *d)
{
    if (!d)
        return;
    free_track(&d->video);
    free_track(&d->audio);
    au_free(d->sidx_segs);
    memset(d, 0, sizeof *d);
}

int mp4_probe_find_moov(const uint8_t *buf, size_t len, uint64_t file_offset, uint64_t *moov_off, uint64_t *moov_size,
                        uint64_t *next_off)
{
    if (!buf || len < 8)
        return 0;
    size_t pos = 0;
    while (pos + 8 <= len) {
        uint32_t sz32 = rd32(buf + pos);
        const uint8_t *typ = buf + pos + 4;
        size_t hdr = 8;
        uint64_t bsz = sz32;
        if (sz32 == 1) {
            if (pos + 16 > len)
                return 0;
            hdr = 16;
            bsz = rd64(buf + pos + 8);
        } else if (sz32 == 0) {
            if (is_box(typ, "moov")) {
                *moov_off = file_offset + pos;
                *moov_size = 0;
                return 1;
            }
            return -1;
        }
        if (bsz < hdr)
            return -1;

        if (is_box(typ, "moov")) {
            *moov_off = file_offset + pos;
            *moov_size = bsz;
            return 1;
        }
        if (pos == 0 && file_offset == 0 && !is_box(typ, "ftyp") && !is_box(typ, "mdat") && !is_box(typ, "free") &&
            !is_box(typ, "skip") && !is_box(typ, "wide") && !is_box(typ, "pnot")) {
            return -1;
        }
        if (bsz > (uint64_t)(len - pos)) {
            /* Box extends past current probe window (e.g. mdat before moov): seek past it */
            *next_off = file_offset + pos + bsz;
            return 2;
        }
        pos += (size_t)bsz;
    }
    *next_off = file_offset + pos;
    return 0;
}

/* ---- ESDS (ISO 14496-1) AudioSpecificConfig parser ---- */

static bool read_esds_len(const uint8_t *p, size_t end, size_t *pos, size_t *out_len)
{
    size_t v = 0;
    for (int i = 0; i < 4; i++) {
        if (*pos >= end)
            return false;
        uint8_t b = p[(*pos)++];
        v = (v << 7) | (b & 0x7Fu);
        if ((b & 0x80u) == 0) {
            *out_len = v;
            return true;
        }
    }
    *out_len = v;
    return true;
}

/* Extracts DecoderSpecificInfo (tag 0x05) payload from an esds box body (after 8-byte header). */
static bool parse_esds_asc(const uint8_t *body, size_t body_len, uint8_t **out_asc, size_t *out_len)
{
    if (!body || body_len < 12)
        return false;
    /* FullBox: 4 bytes version+flags, then ES_Descriptor (tag 0x03) */
    size_t pos = 4;
    while (pos < body_len) {
        uint8_t tag = body[pos++];
        size_t dlen = 0;
        if (!read_esds_len(body, body_len, &pos, &dlen))
            return false;
        if (pos + dlen > body_len)
            dlen = body_len - pos;

        if (tag == 0x03) {
            /* ES_Descriptor: ES_ID(2) + flags(1) + optional fields */
            if (dlen < 3)
                return false;
            uint8_t flags = body[pos + 2];
            size_t p = pos + 3;
            if (flags & 0x80u)
                p += 2; /* dependsOn_ES_ID */
            if (flags & 0x40u) {
                if (p >= pos + dlen)
                    return false;
                p += 1u + body[p]; /* URL */
            }
            if (flags & 0x20u)
                p += 2; /* OCR_ES_Id */
            pos = p;
            continue;
        }
        if (tag == 0x04) {
            /* DecoderConfigDescriptor: 13 bytes fixed header before child descriptors */
            if (dlen < 13)
                return false;
            pos += 13;
            continue;
        }
        if (tag == 0x05 && dlen >= 2 && dlen <= 64) {
            uint8_t *asc = au_alloc(dlen);
            memcpy(asc, body + pos, dlen);
            *out_asc = asc;
            *out_len = dlen;
            return true;
        }
        pos += dlen;
    }
    return false;
}

/* ---- Sample table parsing ---- */

typedef struct SttsEntry {
    uint32_t count;
    uint32_t delta;
} SttsEntry;

typedef struct CttsEntry {
    uint32_t count;
    int32_t offset;
} CttsEntry;

typedef struct StscEntry {
    uint32_t first_chunk;
    uint32_t samples_per_chunk;
} StscEntry;

static bool parse_stsd_video(Mp4Track *tr, const uint8_t *stsd, size_t len)
{
    if (len < 16)
        return false;
    uint32_t entries = rd32(stsd + 12);
    size_t pos = 16;
    for (uint32_t i = 0; i < entries && pos + 8 <= len; i++) {
        size_t eh = 0, en = 0;
        if (!read_box(stsd, pos, len, &eh, &en))
            break;
        if (is_box(stsd + pos + 4, "avc1") || is_box(stsd + pos + 4, "avc3")) {
            if (en >= eh + 78) {
                tr->width = (int)rd16(stsd + pos + eh + 24);
                tr->height = (int)rd16(stsd + pos + eh + 26);
                /* Walk child boxes inside VisualSampleEntry (starts after 78-byte fixed fields) */
                size_t cp = pos + eh + 78;
                size_t cend = pos + en;
                while (cp + 8 <= cend) {
                    size_t ch = 0, cn = 0;
                    if (!read_box(stsd, cp, cend, &ch, &cn))
                        break;
                    if (is_box(stsd + cp + 4, "avcC") && cn > ch) {
                        size_t alen = cn - ch;
                        au_free(tr->avcC);
                        tr->avcC = au_alloc(alen);
                        memcpy(tr->avcC, stsd + cp + ch, alen);
                        tr->avcC_len = alen;
                        return true;
                    }
                    cp += cn;
                }
            }
        }
        pos += en;
    }
    return tr->avcC != NULL;
}

static bool parse_stsd_audio(Mp4Track *tr, const uint8_t *stsd, size_t len)
{
    if (len < 16)
        return false;
    uint32_t entries = rd32(stsd + 12);
    size_t pos = 16;
    for (uint32_t i = 0; i < entries && pos + 8 <= len; i++) {
        size_t eh = 0, en = 0;
        if (!read_box(stsd, pos, len, &eh, &en))
            break;
        if (is_box(stsd + pos + 4, "mp4a") && en >= eh + 28) {
            const uint8_t *e = stsd + pos + eh;
            uint16_t ver = rd16(e + 8);
            tr->channels = rd16(e + 16);
            tr->sample_rate = rd32(e + 24) >> 16;
            size_t fixed = 28;
            if (ver == 1 && en >= eh + 44)
                fixed = 44;
            else if (ver == 2 && en >= eh + 64)
                fixed = 64;

            size_t cp = pos + eh + fixed;
            size_t cend = pos + en;
            while (cp + 8 <= cend) {
                size_t ch = 0, cn = 0;
                if (!read_box(stsd, cp, cend, &ch, &cn))
                    break;
                if (is_box(stsd + cp + 4, "esds") && cn > ch) {
                    if (parse_esds_asc(stsd + cp + ch, cn - ch, &tr->asc, &tr->asc_len))
                        return true;
                } else if (is_box(stsd + cp + 4, "wave") && cn > ch) {
                    /* QuickTime .mov wraps esds inside wave */
                    size_t wp = cp + ch;
                    size_t wend = cp + cn;
                    while (wp + 8 <= wend) {
                        size_t wh = 0, wn = 0;
                        if (!read_box(stsd, wp, wend, &wh, &wn))
                            break;
                        if (is_box(stsd + wp + 4, "esds") && wn > wh) {
                            if (parse_esds_asc(stsd + wp + wh, wn - wh, &tr->asc, &tr->asc_len))
                                return true;
                        }
                        wp += wn;
                    }
                }
                cp += cn;
            }
            /* Fallback: synthesize a minimal 2-byte AAC-LC AudioSpecificConfig if esds was absent */
            if (!tr->asc && tr->sample_rate > 0) {
                static const uint32_t kRates[13] = {96000, 88200, 64000, 48000, 44100, 32000, 24000,
                                                    22050, 16000, 12000, 11025, 8000,  7350};
                int sr_idx = 4; /* 44100 */
                for (int r = 0; r < 13; r++) {
                    if (kRates[r] == tr->sample_rate) {
                        sr_idx = r;
                        break;
                    }
                }
                uint8_t ch = (tr->channels >= 1 && tr->channels <= 6) ? (uint8_t)tr->channels : 2;
                tr->asc = au_alloc(2);
                tr->asc[0] = (uint8_t)((2u << 3) | ((uint32_t)sr_idx >> 1));
                tr->asc[1] = (uint8_t)((((uint32_t)sr_idx & 1u) << 7) | ((uint32_t)ch << 3));
                tr->asc_len = 2;
                return true;
            }
        }
        pos += en;
    }
    return tr->asc != NULL;
}

static bool parse_stbl(Mp4Track *tr, const uint8_t *stbl, size_t len, bool fragmented)
{
    const uint8_t *stsz = NULL, *stsc = NULL, *stco = NULL, *co64 = NULL;
    const uint8_t *stts = NULL, *ctts = NULL, *stss = NULL;
    size_t stsz_n = 0, stsc_n = 0, stco_n = 0, co64_n = 0, stts_n = 0, ctts_n = 0, stss_n = 0;

    size_t pos = 0;
    while (pos + 8 <= len) {
        size_t h = 0, n = 0;
        if (!read_box(stbl, pos, len, &h, &n))
            break;
        const uint8_t *typ = stbl + pos + 4;
        const uint8_t *body = stbl + pos + h;
        size_t blen = n - h;
        if (is_box(typ, "stsd")) {
            if (tr->is_video)
                parse_stsd_video(tr, stbl + pos, n);
            else if (tr->is_audio)
                parse_stsd_audio(tr, stbl + pos, n);
        } else if (is_box(typ, "stsz")) {
            stsz = body;
            stsz_n = blen;
        } else if (is_box(typ, "stsc")) {
            stsc = body;
            stsc_n = blen;
        } else if (is_box(typ, "stco")) {
            stco = body;
            stco_n = blen;
        } else if (is_box(typ, "co64")) {
            co64 = body;
            co64_n = blen;
        } else if (is_box(typ, "stts")) {
            stts = body;
            stts_n = blen;
        } else if (is_box(typ, "ctts")) {
            ctts = body;
            ctts_n = blen;
        } else if (is_box(typ, "stss")) {
            stss = body;
            stss_n = blen;
        }
        pos += n;
    }

    if (tr->is_video && !tr->avcC)
        return false;
    if (tr->is_audio && !tr->asc)
        return false;

    if (fragmented)
        return true;

    if (!stsz || stsz_n < 12 || !stsc || stsc_n < 8 || (!stco && !co64) || !stts || stts_n < 8)
        return false;

    uint32_t const_sz = rd32(stsz + 4);
    uint32_t nsamples = rd32(stsz + 8);
    if (nsamples == 0 || nsamples > kMaxSamples)
        return false;
    if (const_sz == 0 && stsz_n < 12u + (size_t)nsamples * 4u)
        return false;

    uint32_t nchunks = 0;
    bool is_co64 = false;
    if (co64 && co64_n >= 8) {
        nchunks = rd32(co64 + 4);
        if (co64_n < 8u + (size_t)nchunks * 8u)
            return false;
        is_co64 = true;
    } else if (stco && stco_n >= 8) {
        nchunks = rd32(stco + 4);
        if (stco_n < 8u + (size_t)nchunks * 4u)
            return false;
    }
    if (nchunks == 0)
        return false;

    uint32_t nstsc = rd32(stsc + 4);
    if (nstsc == 0 || stsc_n < 8u + (size_t)nstsc * 12u)
        return false;

    uint32_t nstts = rd32(stts + 4);
    if (nstts == 0 || stts_n < 8u + (size_t)nstts * 8u)
        return false;

    Mp4Sample *s = au_calloc((size_t)nsamples * sizeof *s);
    if (!s)
        return false;

    /* 1. Sample sizes */
    for (uint32_t i = 0; i < nsamples; i++)
        s[i].size = const_sz ? const_sz : rd32(stsz + 12u + (size_t)i * 4u);

    /* 2. Byte offsets via stsc + stco/co64 (O(n)) */
    uint32_t sidx = 0;
    for (uint32_t ci = 0; ci < nstsc && sidx < nsamples; ci++) {
        uint32_t first_chunk = rd32(stsc + 8u + (size_t)ci * 12u);
        uint32_t spc = rd32(stsc + 8u + (size_t)ci * 12u + 4u);
        uint32_t next_first = (ci + 1 < nstsc) ? rd32(stsc + 8u + (size_t)(ci + 1) * 12u) : (nchunks + 1u);
        if (first_chunk == 0 || next_first < first_chunk)
            continue;
        for (uint32_t ch = first_chunk; ch < next_first && ch <= nchunks && sidx < nsamples; ch++) {
            uint64_t off = is_co64 ? rd64(co64 + 8u + (size_t)(ch - 1) * 8u) : rd32(stco + 8u + (size_t)(ch - 1) * 4u);
            for (uint32_t k = 0; k < spc && sidx < nsamples; k++) {
                s[sidx].offset = off;
                off += s[sidx].size;
                sidx++;
            }
        }
    }

    /* 3. DTS & duration via stts */
    uint64_t dts = 0;
    sidx = 0;
    for (uint32_t ti = 0; ti < nstts && sidx < nsamples; ti++) {
        uint32_t cnt = rd32(stts + 8u + (size_t)ti * 8u);
        uint32_t delta = rd32(stts + 8u + (size_t)ti * 8u + 4u);
        uint32_t dur_ms = ticks_to_ms(delta, tr->timescale);
        for (uint32_t k = 0; k < cnt && sidx < nsamples; k++) {
            s[sidx].dts_ms = ticks_to_ms(dts, tr->timescale);
            s[sidx].pts_ms = s[sidx].dts_ms;
            s[sidx].dur_ms = dur_ms;
            dts += delta;
            sidx++;
        }
    }
    tr->duration_ms = ticks_to_ms(dts, tr->timescale);

    /* 4. PTS via ctts (if present) */
    if (ctts && ctts_n >= 8) {
        uint8_t ver = ctts[0];
        uint32_t nctts = rd32(ctts + 4);
        if (ctts_n >= 8u + (size_t)nctts * 8u) {
            uint64_t dts2 = 0;
            uint32_t ti = 0, tk = 0;
            uint32_t tcnt = rd32(stts + 8u), tdel = rd32(stts + 12u);
            sidx = 0;
            for (uint32_t ci = 0; ci < nctts && sidx < nsamples; ci++) {
                uint32_t cnt = rd32(ctts + 8u + (size_t)ci * 8u);
                uint32_t raw_off = rd32(ctts + 8u + (size_t)ci * 8u + 4u);
                int64_t cto = (ver == 1) ? (int64_t)(int32_t)raw_off : (int64_t)raw_off;
                for (uint32_t k = 0; k < cnt && sidx < nsamples; k++) {
                    int64_t pts = (int64_t)dts2 + cto;
                    if (pts < 0)
                        pts = 0;
                    s[sidx].pts_ms = ticks_to_ms((uint64_t)pts, tr->timescale);
                    dts2 += tdel;
                    tk++;
                    while (tk >= tcnt && ti + 1 < nstts) {
                        ti++;
                        tk = 0;
                        tcnt = rd32(stts + 8u + (size_t)ti * 8u);
                        tdel = rd32(stts + 8u + (size_t)ti * 8u + 4u);
                    }
                    sidx++;
                }
            }
        }
    }

    /* 5. Keyframes via stss (if absent, every sample is a sync sample) */
    if (stss && stss_n >= 8) {
        uint32_t nss = rd32(stss + 4);
        if (stss_n >= 8u + (size_t)nss * 4u) {
            for (uint32_t i = 0; i < nss; i++) {
                uint32_t num = rd32(stss + 8u + (size_t)i * 4u);
                if (num >= 1 && num <= nsamples)
                    s[num - 1].is_key = 1;
            }
        }
    } else {
        for (uint32_t i = 0; i < nsamples; i++)
            s[i].is_key = 1;
    }

    au_free(tr->samples);
    tr->samples = s;
    tr->sample_count = nsamples;
    tr->sample_cap = nsamples;
    tr->present = true;
    return true;
}

static void parse_trak(Mp4Demux *d, const uint8_t *trak, size_t len)
{
    uint32_t tid = 0;
    uint32_t mdhd_ts = 0;
    uint64_t mdhd_dur = 0;
    bool is_vid = false, is_aud = false;
    const uint8_t *stbl = NULL;
    size_t stbl_len = 0;

    size_t pos = 0;
    while (pos + 8 <= len) {
        size_t h = 0, n = 0;
        if (!read_box(trak, pos, len, &h, &n))
            break;
        const uint8_t *typ = trak + pos + 4;
        const uint8_t *body = trak + pos + h;
        size_t blen = n - h;

        if (is_box(typ, "tkhd") && blen >= 24) {
            uint8_t ver = body[0];
            tid = (ver == 1 && blen >= 28) ? rd32(body + 20) : rd32(body + 12);
        } else if (is_box(typ, "mdia")) {
            size_t mp = 0;
            while (mp + 8 <= blen) {
                size_t mh = 0, mn = 0;
                if (!read_box(body, mp, blen, &mh, &mn))
                    break;
                const uint8_t *mt = body + mp + 4;
                const uint8_t *mb = body + mp + mh;
                size_t mbl = mn - mh;
                if (is_box(mt, "mdhd") && mbl >= 20) {
                    uint8_t ver = mb[0];
                    if (ver == 1 && mbl >= 32) {
                        mdhd_ts = rd32(mb + 20);
                        mdhd_dur = rd64(mb + 24);
                    } else {
                        mdhd_ts = rd32(mb + 12);
                        mdhd_dur = rd32(mb + 16);
                    }
                } else if (is_box(mt, "hdlr") && mbl >= 12) {
                    if (is_box(mb + 8, "vide"))
                        is_vid = true;
                    else if (is_box(mb + 8, "soun"))
                        is_aud = true;
                } else if (is_box(mt, "minf")) {
                    size_t ip = 0;
                    while (ip + 8 <= mbl) {
                        size_t ih = 0, in = 0;
                        if (!read_box(mb, ip, mbl, &ih, &in))
                            break;
                        if (is_box(mb + ip + 4, "stbl")) {
                            stbl = mb + ip + ih;
                            stbl_len = in - ih;
                        }
                        ip += in;
                    }
                }
                mp += mn;
            }
        }
        pos += n;
    }

    if (!stbl || (!is_vid && !is_aud))
        return;

    Mp4Track *dst = is_vid ? &d->video : &d->audio;
    if (dst->present)
        return;

    free_track(dst);
    dst->is_video = is_vid;
    dst->is_audio = is_aud;
    dst->track_id = tid;
    dst->timescale = mdhd_ts ? mdhd_ts : (is_aud ? 48000u : 30000u);
    dst->duration_ms = ticks_to_ms(mdhd_dur, dst->timescale);

    if (parse_stbl(dst, stbl, stbl_len, d->fragmented))
        dst->present = true;
    else
        free_track(dst);
}

bool mp4_demux_parse_moov(Mp4Demux *d, const uint8_t *moov_box, size_t moov_len)
{
    if (!d || !moov_box || moov_len < 16)
        return false;
    size_t mh = 0, mn = 0;
    if (!read_box(moov_box, 0, moov_len, &mh, &mn) || !is_box(moov_box + 4, "moov")) {
        snprintf(d->error, sizeof d->error, "Invalid moov box");
        return false;
    }

    /* Pass 1: mvhd + mvex (check fragmented + trex defaults) */
    uint32_t trex_tid[8], trex_dur[8], trex_sz[8], trex_flg[8];
    int ntrex = 0;

    size_t pos = mh;
    while (pos + 8 <= mn) {
        size_t h = 0, n = 0;
        if (!read_box(moov_box, pos, mn, &h, &n))
            break;
        const uint8_t *typ = moov_box + pos + 4;
        const uint8_t *body = moov_box + pos + h;
        size_t blen = n - h;

        if (is_box(typ, "mvhd") && blen >= 20) {
            uint8_t ver = body[0];
            if (ver == 1 && blen >= 32) {
                d->mvhd_timescale = rd32(body + 20);
                d->duration_ms = ticks_to_ms(rd64(body + 24), d->mvhd_timescale);
            } else {
                d->mvhd_timescale = rd32(body + 12);
                d->duration_ms = ticks_to_ms(rd32(body + 16), d->mvhd_timescale);
            }
        } else if (is_box(typ, "mvex")) {
            d->fragmented = true;
            size_t ep = 0;
            while (ep + 8 <= blen) {
                size_t eh = 0, en = 0;
                if (!read_box(body, ep, blen, &eh, &en))
                    break;
                if (is_box(body + ep + 4, "trex") && en - eh >= 24 && ntrex < 8) {
                    const uint8_t *tb = body + ep + eh;
                    trex_tid[ntrex] = rd32(tb + 4);
                    trex_dur[ntrex] = rd32(tb + 12);
                    trex_sz[ntrex] = rd32(tb + 16);
                    trex_flg[ntrex] = rd32(tb + 20);
                    ntrex++;
                }
                ep += en;
            }
        }
        pos += n;
    }

    /* Pass 2: tracks */
    pos = mh;
    while (pos + 8 <= mn) {
        size_t h = 0, n = 0;
        if (!read_box(moov_box, pos, mn, &h, &n))
            break;
        if (is_box(moov_box + pos + 4, "trak"))
            parse_trak(d, moov_box + pos + h, n - h);
        pos += n;
    }

    /* Attach trex defaults */
    for (int i = 0; i < ntrex; i++) {
        if (d->video.present && d->video.track_id == trex_tid[i]) {
            d->video.trex_dur = trex_dur[i];
            d->video.trex_size = trex_sz[i];
            d->video.trex_flags = trex_flg[i];
        }
        if (d->audio.present && d->audio.track_id == trex_tid[i]) {
            d->audio.trex_dur = trex_dur[i];
            d->audio.trex_size = trex_sz[i];
            d->audio.trex_flags = trex_flg[i];
        }
    }

    if (d->video.present && d->video.duration_ms > d->duration_ms)
        d->duration_ms = d->video.duration_ms;
    if (d->audio.present && d->audio.duration_ms > d->duration_ms)
        d->duration_ms = d->audio.duration_ms;

    if (!d->video.present && !d->audio.present) {
        snprintf(d->error, sizeof d->error, "No playable H.264 or AAC tracks found");
        return false;
    }
    d->ok = true;
    return true;
}

bool mp4_demux_parse_dash_init(Mp4Demux *d, const uint8_t *buf, size_t len)
{
    if (!d || !buf || len < 16)
        return false;
    bool got_moov = false, got_sidx = false;
    size_t pos = 0;
    while (pos + 8 <= len) {
        size_t h = 0, n = 0;
        if (!read_box(buf, pos, len, &h, &n))
            break;
        const uint8_t *typ = buf + pos + 4;
        if (is_box(typ, "moov")) {
            got_moov = mp4_demux_parse_moov(d, buf + pos, n);
        } else if (is_box(typ, "sidx") && n > h + 20) {
            const uint8_t *b = buf + pos + h;
            size_t bl = n - h;
            uint8_t ver = b[0];
            uint32_t ts = rd32(b + 8);
            uint64_t earliest = 0, first_off = 0;
            size_t p = 12;
            if (ver == 0) {
                if (bl < 24)
                    break;
                earliest = rd32(b + p);
                first_off = rd32(b + p + 4);
                p += 8;
            } else {
                if (bl < 32)
                    break;
                earliest = rd64(b + p);
                first_off = rd64(b + p + 8);
                p += 16;
            }
            (void)earliest;
            p += 2; /* reserved */
            uint16_t cnt = rd16(b + p);
            p += 2;
            if (cnt > kMaxSidxSegs)
                cnt = kMaxSidxSegs;
            if (ts == 0)
                ts = 1000u;
            if (cnt > 0 && p + (size_t)cnt * 12u <= bl) {
                au_free(d->sidx_segs);
                d->sidx_segs = au_calloc((size_t)cnt * sizeof(DashSegEntry));
                uint64_t cur_off = (uint64_t)(pos + n) + first_off;
                d->init_end = cur_off;
                uint64_t cur_ticks = 0;
                for (uint16_t i = 0; i < cnt; i++) {
                    uint32_t ref = rd32(b + p);
                    uint32_t dur = rd32(b + p + 4);
                    p += 12;
                    uint32_t rsize = ref & 0x7FFFFFFFu;
                    d->sidx_segs[i].offset = cur_off;
                    d->sidx_segs[i].size = rsize;
                    d->sidx_segs[i].start_ms = ticks_to_ms(cur_ticks, ts);
                    d->sidx_segs[i].dur_ms = ticks_to_ms(dur, ts);
                    cur_off += rsize;
                    cur_ticks += dur;
                }
                d->sidx_count = cnt;
                uint32_t tot_ms = ticks_to_ms(cur_ticks, ts);
                if (tot_ms > d->duration_ms)
                    d->duration_ms = tot_ms;
                got_sidx = true;
            }
        }
        pos += n;
    }
    return got_moov && got_sidx;
}

bool mp4_demux_parse_moof(Mp4Demux *d, bool for_video, const uint8_t *seg_buf, size_t seg_len, uint64_t seg_file_offset,
                          uint32_t seg_start_ms)
{
    if (!d || !seg_buf || seg_len < 16)
        return false;
    Mp4Track *tr = for_video ? &d->video : &d->audio;
    if (!tr->present)
        return false;

    size_t mh = 0, mn = 0;
    if (!read_box(seg_buf, 0, seg_len, &mh, &mn) || !is_box(seg_buf + 4, "moof"))
        return false;

    tr->sample_count = 0;
    uint64_t cur_ticks = ((uint64_t)seg_start_ms * (uint64_t)tr->timescale) / 1000ULL;

    size_t pos = mh;
    while (pos + 8 <= mn) {
        size_t th = 0, tn = 0;
        if (!read_box(seg_buf, pos, mn, &th, &tn))
            break;
        if (!is_box(seg_buf + pos + 4, "traf")) {
            pos += tn;
            continue;
        }
        const uint8_t *tb = seg_buf + pos + th;
        size_t tbl = tn - th;

        uint64_t base_off = seg_file_offset;
        uint32_t def_dur = tr->trex_dur ? tr->trex_dur : (for_video ? 1000u : 1024u);
        uint32_t def_sz = tr->trex_size;
        uint32_t def_flg = tr->trex_flags;
        bool tfhd_base_is_moof = true;

        /* Pass 1: tfhd + tfdt */
        size_t p = 0;
        while (p + 8 <= tbl) {
            size_t bh = 0, bn = 0;
            if (!read_box(tb, p, tbl, &bh, &bn))
                break;
            const uint8_t *bt = tb + p + 4;
            const uint8_t *bb = tb + p + bh;
            size_t bbl = bn - bh;
            if (is_box(bt, "tfhd") && bbl >= 8) {
                uint32_t fl = rd32(bb) & 0xFFFFFFu;
                size_t q = 8;
                if (fl & 0x000001u) {
                    if (q + 8 <= bbl)
                        base_off = rd64(bb + q);
                    q += 8;
                    tfhd_base_is_moof = false;
                }
                if (fl & 0x000002u)
                    q += 4;
                if (fl & 0x000008u) {
                    if (q + 4 <= bbl)
                        def_dur = rd32(bb + q);
                    q += 4;
                }
                if (fl & 0x000010u) {
                    if (q + 4 <= bbl)
                        def_sz = rd32(bb + q);
                    q += 4;
                }
                if (fl & 0x000020u) {
                    if (q + 4 <= bbl)
                        def_flg = rd32(bb + q);
                    q += 4;
                }
                if (fl & 0x020000u)
                    tfhd_base_is_moof = true;
            } else if (is_box(bt, "tfdt") && bbl >= 8) {
                uint8_t ver = bb[0];
                if (ver == 1 && bbl >= 12)
                    cur_ticks = rd64(bb + 4);
                else
                    cur_ticks = rd32(bb + 4);
            }
            p += bn;
        }
        if (tfhd_base_is_moof)
            base_off = seg_file_offset;

        /* Pass 2: trun */
        uint64_t running_off = base_off;
        p = 0;
        while (p + 8 <= tbl) {
            size_t bh = 0, bn = 0;
            if (!read_box(tb, p, tbl, &bh, &bn))
                break;
            if (is_box(tb + p + 4, "trun") && bn - bh >= 8) {
                const uint8_t *bb = tb + p + bh;
                size_t bbl = bn - bh;
                uint8_t ver = bb[0];
                uint32_t fl = rd32(bb) & 0xFFFFFFu;
                uint32_t scnt = rd32(bb + 4);
                size_t q = 8;
                uint64_t data_off = running_off;
                if (fl & 0x000001u) {
                    if (q + 4 <= bbl)
                        data_off = base_off + (int64_t)(int32_t)rd32(bb + q);
                    q += 4;
                }
                uint32_t first_flg = def_flg;
                bool has_first_flg = false;
                if (fl & 0x000004u) {
                    if (q + 4 <= bbl)
                        first_flg = rd32(bb + q);
                    q += 4;
                    has_first_flg = true;
                }

                if (tr->sample_count + scnt > tr->sample_cap) {
                    uint32_t ncap = tr->sample_count + scnt + 64u;
                    Mp4Sample *ns = au_realloc(tr->samples, (size_t)ncap * sizeof *ns);
                    tr->samples = ns;
                    tr->sample_cap = ncap;
                }

                for (uint32_t i = 0; i < scnt; i++) {
                    uint32_t sdur = def_dur;
                    uint32_t ssz = def_sz;
                    uint32_t sflg = (i == 0 && has_first_flg) ? first_flg : def_flg;
                    int64_t cto = 0;
                    if (fl & 0x000100u) {
                        if (q + 4 > bbl)
                            break;
                        sdur = rd32(bb + q);
                        q += 4;
                    }
                    if (fl & 0x000200u) {
                        if (q + 4 > bbl)
                            break;
                        ssz = rd32(bb + q);
                        q += 4;
                    }
                    if (fl & 0x000400u) {
                        if (q + 4 > bbl)
                            break;
                        sflg = rd32(bb + q);
                        q += 4;
                    }
                    if (fl & 0x000800u) {
                        if (q + 4 > bbl)
                            break;
                        uint32_t r = rd32(bb + q);
                        cto = (ver == 1) ? (int64_t)(int32_t)r : (int64_t)r;
                        q += 4;
                    }

                    Mp4Sample *out = &tr->samples[tr->sample_count++];
                    out->offset = data_off;
                    out->size = ssz;
                    out->dts_ms = ticks_to_ms(cur_ticks, tr->timescale);
                    int64_t pts = (int64_t)cur_ticks + cto;
                    if (pts < 0)
                        pts = 0;
                    out->pts_ms = ticks_to_ms((uint64_t)pts, tr->timescale);
                    out->dur_ms = ticks_to_ms(sdur, tr->timescale);
                    /* ISO 14496-12 sample_is_non_sync_sample = bit 16 */
                    out->is_key = (!for_video || (i == 0 && (sflg & 0x00010000u) == 0)) ? 1 : 0;

                    data_off += ssz;
                    cur_ticks += sdur;
                }
                running_off = data_off;
            }
            p += bn;
        }
        pos += tn;
    }
    return tr->sample_count > 0;
}

uint32_t mp4_track_find_sample_at_ms(const Mp4Track *tr, uint32_t target_ms)
{
    if (!tr || !tr->samples || tr->sample_count == 0)
        return 0;
    uint32_t lo = 0, hi = tr->sample_count - 1;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo + 1) / 2;
        if (tr->samples[mid].dts_ms <= target_ms)
            lo = mid;
        else
            hi = mid - 1;
    }
    return lo;
}

uint32_t mp4_track_find_keyframe(const Mp4Track *tr, uint32_t target_ms)
{
    if (!tr || !tr->samples || tr->sample_count == 0)
        return 0;
    uint32_t idx = mp4_track_find_sample_at_ms(tr, target_ms);
    while (idx > 0 && !tr->samples[idx].is_key)
        idx--;
    return idx;
}

uint32_t mp4_track_find_nearest_keyframe(const Mp4Track *tr, uint32_t target_ms)
{
    if (!tr || !tr->samples || tr->sample_count == 0)
        return 0;
    uint32_t idx = mp4_track_find_sample_at_ms(tr, target_ms);
    uint32_t prev = idx;
    while (prev > 0 && !tr->samples[prev].is_key)
        prev--;
    uint32_t next = idx;
    while (next + 1 < tr->sample_count && !tr->samples[next].is_key)
        next++;
    if (tr->samples[next].is_key) {
        uint32_t d_prev = (target_ms >= tr->samples[prev].pts_ms) ? (target_ms - tr->samples[prev].pts_ms)
                                                                  : (tr->samples[prev].pts_ms - target_ms);
        uint32_t d_next = (tr->samples[next].pts_ms >= target_ms) ? (tr->samples[next].pts_ms - target_ms)
                                                                  : (target_ms - tr->samples[next].pts_ms);
        if (d_next < d_prev)
            return next;
    }
    return prev;
}

int mp4_demux_find_sidx_at_ms(const Mp4Demux *d, uint32_t target_ms)
{
    if (!d || !d->sidx_segs || d->sidx_count == 0)
        return -1;
    uint32_t lo = 0, hi = d->sidx_count - 1;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo + 1) / 2;
        if (d->sidx_segs[mid].start_ms <= target_ms)
            lo = mid;
        else
            hi = mid - 1;
    }
    return (int)lo;
}

int mp4_demux_find_nearest_sidx(const Mp4Demux *d, uint32_t target_ms)
{
    int seg = mp4_demux_find_sidx_at_ms(d, target_ms);
    if (seg < 0)
        return -1;
    if ((uint32_t)(seg + 1) < d->sidx_count) {
        uint32_t d_cur = (target_ms >= d->sidx_segs[seg].start_ms) ? (target_ms - d->sidx_segs[seg].start_ms)
                                                                   : (d->sidx_segs[seg].start_ms - target_ms);
        uint32_t d_nxt = (d->sidx_segs[seg + 1].start_ms >= target_ms) ? (d->sidx_segs[seg + 1].start_ms - target_ms)
                                                                       : (target_ms - d->sidx_segs[seg + 1].start_ms);
        if (d_nxt < d_cur)
            return seg + 1;
    }
    return seg;
}
