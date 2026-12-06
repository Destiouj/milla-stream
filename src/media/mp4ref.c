/* Portable MP4 box scanner and QuickTime 6 reference movie (.mov) rewriter.
 * See mp4ref.h. */
#include "mp4ref.h"

#include <stdio.h>
#include <string.h>

enum {
    ST_HDR = 0,
    ST_SKIP = 1,
    ST_MOOV = 2,
    ST_DONE = 3,
    ST_ERR = 4,
    ST_MOOF = 5,
    ST_WEBM = 6
};

enum {
    W_ID = 0,
    W_SIZE = 1,
    W_LEAF = 2,
    W_BLK_HDR = 3,
    W_SKIP = 4,
    W_BLK_PAY = 5
};

#define AU_MP4_WEBM_CHUNK_SAMPLES 50u /* 50 x 20ms = 1.0 s contiguous QuickTime chunks */

#define AU_MP4_MAX_MOOV (8u * 1024u * 1024u) /* 8 MB cap for Mac OS 9 safety */
#define AU_MP4_MAX_MOOF (512u * 1024u)       /* 512 KB cap per DASH moof fragment */
#define AU_MP4_MAX_SAMPLES 250000u           /* ~90 min of 20ms audio */
#define AU_MP4_SKIP_MAX 65536u               /* read through tiny boxes; Range-jump bigger ones */
#define AU_MP4_MAX_TOP_BOXES 2048
#define AU_MP4_MAX_NEST_DEPTH 16
#define AU_MP4_AAC_SPP 1024u
#define AU_MP4_VAR_COMP ((uint16_t)0xFFFEu) /* -2 as uint16_t */

static uint16_t rd16_le(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32_le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t rd32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint64_t rd64(const uint8_t *p)
{
    return ((uint64_t)rd32(p) << 32) | (uint64_t)rd32(p + 4);
}

static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static bool is_type(const uint8_t *t, const char name[4])
{
    return memcmp(t, name, 4) == 0;
}

static bool is_container(const uint8_t *t)
{
    return is_type(t, "moov") || is_type(t, "trak") || is_type(t, "mdia") || is_type(t, "minf") ||
           is_type(t, "dinf") || is_type(t, "stbl") || is_type(t, "edts") || is_type(t, "udta");
}

static bool is_plausible_first_box(const uint8_t *t)
{
    return is_type(t, "ftyp") || is_type(t, "moov") || is_type(t, "mdat") || is_type(t, "free") ||
           is_type(t, "skip") || is_type(t, "wide") || is_type(t, "pnot");
}

static void set_err(AuMp4MoovScan *s, const char *msg)
{
    s->state = ST_ERR;
    snprintf(s->error, sizeof s->error, "%s", msg ? msg : "MP4 error");
}

static bool box_at(const uint8_t *b, size_t off, size_t end, size_t *hdr_len, size_t *box_len);

static void append_u32_be(AuBuf *b, uint32_t v)
{
    uint8_t tmp[4];
    wr32(tmp, v);
    au_buf_append(b, tmp, 4);
}

static void append_u16_be(AuBuf *b, uint16_t v)
{
    uint8_t tmp[2];
    wr16(tmp, v);
    au_buf_append(b, tmp, 2);
}

static void append_sample_dur(AuMp4MoovScan *s, uint32_t dur)
{
    if (dur == 0)
        dur = 1;
    if (s->stts_runs.len >= 8) {
        uint8_t *last = (uint8_t *)s->stts_runs.data + s->stts_runs.len - 8;
        if (rd32(last + 4) == dur) {
            wr32(last, rd32(last) + 1u);
            s->total_dur += (uint64_t)dur;
            return;
        }
    }
    append_u32_be(&s->stts_runs, 1u);
    append_u32_be(&s->stts_runs, dur);
    s->total_dur += (uint64_t)dur;
}

/* Inspects an init 'moov' box: returns true if fragmented DASH (contains 'mvex'
 * and a track whose 'stsz' has 0 samples), capturing track_id, trex defaults,
 * and mvhd/mdhd timescales. */
static bool dash_detect_init_moov(AuMp4MoovScan *s)
{
    const uint8_t *b = (const uint8_t *)s->moov.data;
    size_t len = s->moov.len;
    size_t mh = 0, mn = 0;
    if (!b || !box_at(b, 0, len, &mh, &mn))
        return false;

    bool has_mvex = false;
    uint32_t trex_tids[8], trex_durs[8], trex_szs[8];
    int n_trex = 0;
    uint32_t mvhd_ts = 1000u;
    uint32_t empty_tid = 0, empty_mdhd_ts = 48000u;

    size_t off = mh;
    while (off + 8 <= mn) {
        size_t h = 0, n = 0;
        if (!box_at(b, off, mn, &h, &n))
            break;
        const uint8_t *t = b + off + 4;
        size_t cs = off + h, ce = off + n;
        if (is_type(t, "mvhd") && ce - cs >= 20) {
            uint8_t ver = b[cs];
            mvhd_ts = (ver == 1 && ce - cs >= 28) ? rd32(b + cs + 20) : rd32(b + cs + 12);
        } else if (is_type(t, "mvex")) {
            has_mvex = true;
            size_t mo = cs;
            while (mo + 8 <= ce) {
                size_t th = 0, tn = 0;
                if (!box_at(b, mo, ce, &th, &tn))
                    break;
                if (is_type(b + mo + 4, "trex") && tn - th >= 24 && n_trex < 8) {
                    trex_tids[n_trex] = rd32(b + mo + th + 4);
                    trex_durs[n_trex] = rd32(b + mo + th + 12);
                    trex_szs[n_trex] = rd32(b + mo + th + 16);
                    n_trex++;
                }
                mo += tn;
            }
        } else if (is_type(t, "trak") && empty_tid == 0) {
            uint32_t tid = 0, md_ts = 0;
            bool stsz_empty = false;
            size_t to = cs;
            while (to + 8 <= ce) {
                size_t th = 0, tn = 0;
                if (!box_at(b, to, ce, &th, &tn))
                    break;
                if (is_type(b + to + 4, "tkhd") && tn - th >= 24) {
                    uint8_t ver = b[to + th];
                    tid = (ver == 1 && tn - th >= 28) ? rd32(b + to + th + 20) : rd32(b + to + th + 12);
                } else if (is_type(b + to + 4, "mdia")) {
                    size_t mdo = to + th, mde = to + tn;
                    while (mdo + 8 <= mde) {
                        size_t m2h = 0, m2n = 0;
                        if (!box_at(b, mdo, mde, &m2h, &m2n))
                            break;
                        if (is_type(b + mdo + 4, "mdhd") && m2n - m2h >= 20) {
                            uint8_t ver = b[mdo + m2h];
                            md_ts = (ver == 1 && m2n - m2h >= 28) ? rd32(b + mdo + m2h + 20) : rd32(b + mdo + m2h + 12);
                        } else if (is_type(b + mdo + 4, "minf")) {
                            size_t mio = mdo + m2h, mie = mdo + m2n;
                            while (mio + 8 <= mie) {
                                size_t m3h = 0, m3n = 0;
                                if (!box_at(b, mio, mie, &m3h, &m3n))
                                    break;
                                if (is_type(b + mio + 4, "stbl")) {
                                    size_t so = mio + m3h, se = mio + m3n;
                                    while (so + 8 <= se) {
                                        size_t sh = 0, sn = 0;
                                        if (!box_at(b, so, se, &sh, &sn))
                                            break;
                                        if (is_type(b + so + 4, "stsz") && sn - sh >= 12) {
                                            if (rd32(b + so + sh + 8) == 0)
                                                stsz_empty = true;
                                        }
                                        so += sn;
                                    }
                                }
                                mio += m3n;
                            }
                        }
                        mdo += m2n;
                    }
                }
                to += tn;
            }
            if (stsz_empty && tid != 0) {
                empty_tid = tid;
                empty_mdhd_ts = md_ts ? md_ts : 48000u;
            }
        }
        off += n;
    }

    if (!has_mvex || empty_tid == 0)
        return false;

    s->dash_mode = true;
    s->dash_track_id = empty_tid;
    s->dash_trex_dur = 0;
    s->dash_trex_size = 0;
    for (int k = 0; k < n_trex; k++) {
        if (trex_tids[k] == empty_tid) {
            s->dash_trex_dur = trex_durs[k];
            s->dash_trex_size = trex_szs[k];
            break;
        }
    }
    s->dash_mvhd_ts = mvhd_ts ? mvhd_ts : 1000u;
    s->dash_mdhd_ts = empty_mdhd_ts;
    return true;
}

static bool dash_parse_moof(AuMp4MoovScan *s)
{
    const uint8_t *b = (const uint8_t *)s->frag.data;
    size_t len = s->frag.len;
    size_t mh = 0, mn = 0;
    if (!b || !box_at(b, 0, len, &mh, &mn))
        return false;

    size_t off = mh;
    while (off + 8 <= mn) {
        size_t h = 0, n = 0;
        if (!box_at(b, off, mn, &h, &n))
            break;
        if (!is_type(b + off + 4, "traf")) {
            off += n;
            continue;
        }
        size_t cs = off + h, ce = off + n;
        uint32_t track_id = 0;
        uint64_t base_off = s->frag_pos;
        uint32_t def_dur = s->dash_trex_dur;
        uint32_t def_sz = s->dash_trex_size;
        uint64_t running_off = s->frag_pos;

        /* First pass inside traf: find tfhd */
        size_t to = cs;
        while (to + 8 <= ce) {
            size_t th = 0, tn = 0;
            if (!box_at(b, to, ce, &th, &tn))
                break;
            if (is_type(b + to + 4, "tfhd") && tn - th >= 8) {
                size_t p = to + th;
                size_t pend = to + tn;
                uint32_t flags = rd32(b + p) & 0xFFFFFFu;
                track_id = rd32(b + p + 4);
                p += 8;
                if ((flags & 0x000001u) && p + 8 <= pend) {
                    base_off = rd64(b + p);
                    p += 8;
                } else {
                    base_off = s->frag_pos;
                }
                if ((flags & 0x000002u) && p + 4 <= pend)
                    p += 4;
                if ((flags & 0x000008u) && p + 4 <= pend) {
                    def_dur = rd32(b + p);
                    p += 4;
                }
                if ((flags & 0x000010u) && p + 4 <= pend) {
                    def_sz = rd32(b + p);
                    p += 4;
                }
                running_off = base_off;
            }
            to += tn;
        }

        if (track_id != s->dash_track_id) {
            off += n;
            continue;
        }

        /* Second pass inside traf: parse every trun */
        to = cs;
        while (to + 8 <= ce) {
            size_t th = 0, tn = 0;
            if (!box_at(b, to, ce, &th, &tn))
                break;
            if (is_type(b + to + 4, "trun") && tn - th >= 8) {
                size_t p = to + th;
                size_t pend = to + tn;
                uint32_t flags = rd32(b + p) & 0xFFFFFFu;
                uint32_t cnt = rd32(b + p + 4);
                p += 8;
                int64_t data_off = 0;
                bool has_doff = false;
                if ((flags & 0x000001u) && p + 4 <= pend) {
                    data_off = (int64_t)(int32_t)rd32(b + p);
                    has_doff = true;
                    p += 4;
                }
                if ((flags & 0x000004u) && p + 4 <= pend)
                    p += 4;

                uint64_t chunk_off = has_doff ? (uint64_t)((int64_t)base_off + data_off) : running_off;
                if (cnt > 0 && chunk_off <= 0xFFFFFFFFu && s->sample_count + cnt <= AU_MP4_MAX_SAMPLES) {
                    uint32_t actual_cnt = 0;
                    uint64_t bytes_in_run = 0;
                    for (uint32_t k = 0; k < cnt; k++) {
                        uint32_t dur = def_dur;
                        uint32_t sz = def_sz;
                        if (flags & 0x000100u) {
                            if (p + 4 > pend)
                                break;
                            dur = rd32(b + p);
                            p += 4;
                        }
                        if (flags & 0x000200u) {
                            if (p + 4 > pend)
                                break;
                            sz = rd32(b + p);
                            p += 4;
                        }
                        if (flags & 0x000400u) {
                            if (p + 4 > pend)
                                break;
                            p += 4;
                        }
                        if (flags & 0x000800u) {
                            if (p + 4 > pend)
                                break;
                            p += 4;
                        }
                        append_u32_be(&s->sample_sizes, sz);
                        append_sample_dur(s, dur);
                        bytes_in_run += sz;
                        actual_cnt++;
                    }
                    if (actual_cnt > 0) {
                        append_u32_be(&s->chunk_offs, (uint32_t)chunk_off);
                        append_u32_be(&s->chunk_counts, actual_cnt);
                        s->sample_count += actual_cnt;
                        running_off = chunk_off + bytes_in_run;
                    }
                }
            }
            to += tn;
        }
        off += n;
    }
    return true;
}

static void emit_stbl_tables(const AuMp4MoovScan *s, AuBuf *out)
{
    /* stts */
    uint32_t stts_n = (uint32_t)(s->stts_runs.len / 8u);
    append_u32_be(out, 16u + stts_n * 8u);
    au_buf_append(out, "stts", 4);
    append_u32_be(out, 0);
    append_u32_be(out, stts_n);
    if (s->stts_runs.len > 0)
        au_buf_append(out, s->stts_runs.data, s->stts_runs.len);

    /* stsc (RLE-compressed over chunk_counts) */
    AuBuf stsc_entries;
    au_buf_init(&stsc_entries);
    uint32_t nchunks = (uint32_t)(s->chunk_counts.len / 4u);
    uint32_t prev_spc = 0;
    for (uint32_t ci = 0; ci < nchunks; ci++) {
        uint32_t spc = rd32((const uint8_t *)s->chunk_counts.data + ci * 4u);
        if (ci == 0 || spc != prev_spc) {
            append_u32_be(&stsc_entries, ci + 1u); /* 1-based first_chunk */
            append_u32_be(&stsc_entries, spc);
            append_u32_be(&stsc_entries, 1u); /* sample_description_index */
            prev_spc = spc;
        }
    }
    uint32_t stsc_n = (uint32_t)(stsc_entries.len / 12u);
    append_u32_be(out, 16u + stsc_n * 12u);
    au_buf_append(out, "stsc", 4);
    append_u32_be(out, 0);
    append_u32_be(out, stsc_n);
    if (stsc_entries.len > 0)
        au_buf_append(out, stsc_entries.data, stsc_entries.len);
    au_buf_free(&stsc_entries);

    /* stsz */
    append_u32_be(out, 20u + s->sample_count * 4u);
    au_buf_append(out, "stsz", 4);
    append_u32_be(out, 0);
    append_u32_be(out, 0); /* variable sample sizes */
    append_u32_be(out, s->sample_count);
    if (s->sample_sizes.len > 0)
        au_buf_append(out, s->sample_sizes.data, s->sample_sizes.len);

    /* stco */
    uint32_t stco_n = (uint32_t)(s->chunk_offs.len / 4u);
    append_u32_be(out, 16u + stco_n * 4u);
    au_buf_append(out, "stco", 4);
    append_u32_be(out, 0);
    append_u32_be(out, stco_n);
    if (s->chunk_offs.len > 0)
        au_buf_append(out, s->chunk_offs.data, s->chunk_offs.len);
}

/* Rebuilds the DASH init 'moov' into a standard flattened QuickTime 'moov' by
 * stripping 'mvex', updating durations, and injecting stts/stsc/stsz/stco. */
static bool dash_finalize_moov(AuMp4MoovScan *s)
{
    if (s->sample_count == 0 || s->chunk_offs.len == 0)
        return false;
    const uint8_t *in = (const uint8_t *)s->moov.data;
    size_t in_len = s->moov.len;
    size_t mh = 0, mn = 0;
    if (!in || !box_at(in, 0, in_len, &mh, &mn))
        return false;

    uint64_t mvhd_dur = s->dash_mdhd_ts ? (s->total_dur * (uint64_t)s->dash_mvhd_ts) / (uint64_t)s->dash_mdhd_ts : s->total_dur;
    if (mvhd_dur > 0xFFFFFFFFu)
        mvhd_dur = 0xFFFFFFFFu;
    uint64_t mdhd_dur = s->total_dur > 0xFFFFFFFFu ? 0xFFFFFFFFu : s->total_dur;

    AuBuf out;
    au_buf_init(&out);
    append_u32_be(&out, 0);
    au_buf_append(&out, "moov", 4);

    typedef struct {
        size_t off;
        size_t end;
        size_t size_at;
        bool in_stbl;
        bool target_trak;
    } DFrame;
    DFrame st[AU_MP4_MAX_NEST_DEPTH];
    int sp = 0;
    st[0].off = mh;
    st[0].end = mn;
    st[0].size_at = 0;
    st[0].in_stbl = false;
    st[0].target_trak = false;

    while (sp >= 0) {
        DFrame *f = &st[sp];
        if (f->off + 8 > f->end) {
            if (f->in_stbl && f->target_trak)
                emit_stbl_tables(s, &out);
            uint32_t bsz = (uint32_t)(out.len - f->size_at);
            wr32((uint8_t *)out.data + f->size_at, bsz);
            sp--;
            continue;
        }
        size_t h = 0, n = 0;
        if (!box_at(in, f->off, f->end, &h, &n)) {
            au_buf_free(&out);
            return false;
        }
        const uint8_t *t = in + f->off + 4;
        size_t bs = f->off + h, be = f->off + n;
        f->off = be;

        if (is_type(t, "mvex"))
            continue;
        if (f->in_stbl && f->target_trak &&
            (is_type(t, "stts") || is_type(t, "stsc") || is_type(t, "stsz") || is_type(t, "stco") ||
             is_type(t, "co64")))
            continue;

        size_t sz_at = out.len;
        append_u32_be(&out, 0);
        au_buf_append(&out, t, 4);

        if (is_container(t)) {
            if (sp + 1 >= AU_MP4_MAX_NEST_DEPTH) {
                au_buf_free(&out);
                return false;
            }
            bool tmatch = f->target_trak;
            if (is_type(t, "trak")) {
                tmatch = false;
                size_t to = bs;
                while (to + 8 <= be) {
                    size_t th = 0, tn = 0;
                    if (!box_at(in, to, be, &th, &tn))
                        break;
                    if (is_type(in + to + 4, "tkhd") && tn - th >= 24) {
                        uint8_t ver = in[to + th];
                        uint32_t tid = (ver == 1 && tn - th >= 28) ? rd32(in + to + th + 20) : rd32(in + to + th + 12);
                        tmatch = (tid == s->dash_track_id);
                        break;
                    }
                    to += tn;
                }
            }
            sp++;
            st[sp].off = bs;
            st[sp].end = be;
            st[sp].size_at = sz_at;
            st[sp].in_stbl = is_type(t, "stbl");
            st[sp].target_trak = tmatch;
            continue;
        }

        size_t body_at = out.len;
        size_t blen = be - bs;
        au_buf_append(&out, in + bs, blen);
        uint8_t *bp = (uint8_t *)out.data + body_at;

        if (is_type(t, "mvhd") && blen >= 20) {
            if (bp[0] == 0)
                wr32(bp + 16, (uint32_t)mvhd_dur);
            else if (bp[0] == 1 && blen >= 32) {
                wr32(bp + 24, 0);
                wr32(bp + 28, (uint32_t)mvhd_dur);
            }
        } else if (f->target_trak && is_type(t, "tkhd") && blen >= 24) {
            if (bp[0] == 0)
                wr32(bp + 20, (uint32_t)mvhd_dur);
            else if (bp[0] == 1 && blen >= 36) {
                wr32(bp + 28, 0);
                wr32(bp + 32, (uint32_t)mvhd_dur);
            }
        } else if (f->target_trak && is_type(t, "mdhd") && blen >= 20) {
            if (bp[0] == 0)
                wr32(bp + 16, (uint32_t)mdhd_dur);
            else if (bp[0] == 1 && blen >= 32) {
                wr32(bp + 24, 0);
                wr32(bp + 28, (uint32_t)mdhd_dur);
            }
        }
        wr32((uint8_t *)out.data + sz_at, (uint32_t)(out.len - sz_at));
    }

    au_buf_free(&s->moov);
    s->moov = out;
    return true;
}

/* ---- Streaming WebM / Matroska Opus ('A_OPUS') parser & moov synthesizer ---- */

/* RFC 6716 Section 3.1: exact 48 kHz sample duration of an Opus packet from its TOC byte. */
static uint32_t opus_toc_samples(uint8_t toc, uint8_t b1)
{
    uint32_t cfg = (uint32_t)(toc >> 3);
    uint32_t frame_samp;
    if (cfg < 12u) {
        static const uint32_t kSilk[4] = {480u, 960u, 1920u, 2880u};
        frame_samp = kSilk[cfg & 3u];
    } else if (cfg < 16u) {
        frame_samp = (cfg & 1u) ? 960u : 480u;
    } else {
        static const uint32_t kCelt[4] = {120u, 240u, 480u, 960u};
        frame_samp = kCelt[cfg & 3u];
    }
    uint32_t code = (uint32_t)(toc & 3u);
    uint32_t nframes = (code == 0u) ? 1u : ((code == 3u) ? (uint32_t)(b1 & 0x3Fu) : 2u);
    if (nframes == 0u)
        nframes = 1u;
    return frame_samp * nframes;
}

static size_t ebml_vint_width(uint8_t b0, size_t max_w)
{
    for (size_t w = 1; w <= max_w; w++) {
        if (b0 & (uint8_t)(0x80u >> (w - 1)))
            return w;
    }
    return 0;
}

static void webm_commit_track(AuMp4MoovScan *s)
{
    if (s->webm_cur_is_opus && s->webm_cur_track != 0 && s->webm_opus_track == 0) {
        s->webm_opus_track = s->webm_cur_track;
        s->webm_opus_priv_len = s->webm_cur_priv_len;
        if (s->webm_cur_priv_len > 0)
            memcpy(s->webm_opus_priv, s->webm_cur_priv, s->webm_cur_priv_len);
        s->webm_opus_ch = s->webm_cur_ch ? s->webm_cur_ch : 2u;
    }
}

static bool webm_is_master(uint32_t id)
{
    return id == 0x1A45DFA3u || /* EBML */
           id == 0x18538067u || /* Segment */
           id == 0x1654AE6Bu || /* Tracks */
           id == 0xAEu ||       /* TrackEntry */
           id == 0xE1u ||       /* Audio */
           id == 0x1F43B675u || /* Cluster */
           id == 0xA0u;         /* BlockGroup */
}

static bool webm_is_wanted_leaf(uint32_t id)
{
    return id == 0xD7u ||   /* TrackNumber */
           id == 0x83u ||   /* TrackType */
           id == 0x86u ||   /* CodecID */
           id == 0x63A2u || /* CodecPrivate */
           id == 0x9Fu;     /* Channels */
}

static uint64_t read_be_uint(const uint8_t *p, size_t n)
{
    uint64_t v = 0;
    for (size_t i = 0; i < n; i++)
        v = (v << 8) | p[i];
    return v;
}

static void webm_handle_leaf(AuMp4MoovScan *s)
{
    const uint8_t *p = s->webm_leaf;
    size_t n = s->webm_leaf_len;
    if (s->webm_elem_id == 0xD7u && n >= 1 && n <= 4) {
        s->webm_cur_track = (uint32_t)read_be_uint(p, n);
    } else if (s->webm_elem_id == 0x83u && n >= 1 && n <= 4) {
        s->webm_cur_type = (uint32_t)read_be_uint(p, n);
    } else if (s->webm_elem_id == 0x86u) {
        if (n >= 6 && memcmp(p, "A_OPUS", 6) == 0)
            s->webm_cur_is_opus = true;
    } else if (s->webm_elem_id == 0x63A2u) {
        size_t cp = n < sizeof(s->webm_cur_priv) ? n : sizeof(s->webm_cur_priv);
        memcpy(s->webm_cur_priv, p, cp);
        s->webm_cur_priv_len = cp;
    } else if (s->webm_elem_id == 0x9Fu && n >= 1 && n <= 4) {
        s->webm_cur_ch = (uint32_t)read_be_uint(p, n);
    }
}

static void webm_record_contig_sample(AuMp4MoovScan *s, uint32_t pkt_len, uint32_t dur)
{
    if (s->webm_chunk_samples == 0 || s->webm_chunk_samples >= AU_MP4_WEBM_CHUNK_SAMPLES || s->chunk_counts.len < 4) {
        append_u32_be(&s->chunk_offs, (uint32_t)s->webm_pkt_out_pos);
        append_u32_be(&s->chunk_counts, 1u);
        s->webm_chunk_samples = 1u;
    } else {
        uint8_t *last = (uint8_t *)s->chunk_counts.data + s->chunk_counts.len - 4;
        wr32(last, rd32(last) + 1u);
        s->webm_chunk_samples++;
    }
    append_u32_be(&s->sample_sizes, pkt_len);
    append_sample_dur(s, dur);
    s->sample_count++;
}

static void webm_handle_block_hdr(AuMp4MoovScan *s)
{
    s->webm_emit_payload = false;
    if (s->webm_opus_track == 0 || s->webm_blk_len < 4)
        return;
    size_t tw = ebml_vint_width(s->webm_blk[0], 4);
    if (tw == 0 || tw + 3 > s->webm_blk_len)
        return;
    uint32_t tnum = (uint32_t)(s->webm_blk[0] & (uint8_t)((1u << (8u - tw)) - 1u));
    for (size_t j = 1; j < tw; j++)
        tnum = (tnum << 8) | s->webm_blk[j];
    if (tnum != s->webm_opus_track)
        return;

    uint8_t flags = s->webm_blk[tw + 2];
    uint8_t lacing = (uint8_t)((flags >> 1) & 3u);
    size_t hdr_end = tw + 3u;
    if (s->webm_elem_size <= hdr_end)
        return;

    if (lacing == 0u) {
        uint64_t pkt_len = s->webm_elem_size - (uint64_t)hdr_end;
        if (pkt_len > 0 && pkt_len <= 0xFFFFFFu && s->sample_count < AU_MP4_MAX_SAMPLES) {
            uint8_t toc = (hdr_end < s->webm_blk_len) ? s->webm_blk[hdr_end] : 0xF8u;
            uint8_t b1 = (hdr_end + 1u < s->webm_blk_len) ? s->webm_blk[hdr_end + 1u] : 0u;
            uint32_t dur = opus_toc_samples(toc, b1);
            if (s->webm_pkt_write) {
                if (s->webm_pkt_out_pos + pkt_len <= 0xFFFFFFFFu) {
                    webm_record_contig_sample(s, (uint32_t)pkt_len, dur);
                    if (s->webm_blk_len > hdr_end) {
                        size_t pre = s->webm_blk_len - hdr_end;
                        s->webm_pkt_write(s->webm_pkt_ctx, s->webm_blk + hdr_end, pre);
                        s->webm_pkt_out_pos += (uint64_t)pre;
                    }
                    s->webm_emit_payload = true;
                }
            } else {
                uint64_t pkt_off = s->webm_blk_start + (uint64_t)hdr_end;
                if (pkt_off <= 0xFFFFFFFFu) {
                    append_u32_be(&s->chunk_offs, (uint32_t)pkt_off);
                    append_u32_be(&s->chunk_counts, 1u);
                    append_u32_be(&s->sample_sizes, (uint32_t)pkt_len);
                    append_sample_dur(s, dur);
                    s->sample_count++;
                }
            }
        }
    } else if (lacing == 2u && hdr_end + 1u < s->webm_blk_len) {
        /* Fixed-size lacing */
        uint32_t nf = (uint32_t)s->webm_blk[hdr_end] + 1u;
        uint64_t body = s->webm_elem_size - (uint64_t)(hdr_end + 1u);
        uint64_t flen = nf ? (body / nf) : 0;
        uint8_t toc = (hdr_end + 1u < s->webm_blk_len) ? s->webm_blk[hdr_end + 1u] : 0xF8u;
        uint8_t b1 = (hdr_end + 2u < s->webm_blk_len) ? s->webm_blk[hdr_end + 2u] : 0u;
        uint32_t dur = opus_toc_samples(toc, b1);
        if (s->webm_pkt_write) {
            if (flen > 0 && flen * nf == body && s->webm_pkt_out_pos + body <= 0xFFFFFFFFu &&
                s->sample_count + nf <= AU_MP4_MAX_SAMPLES) {
                uint64_t save_pos = s->webm_pkt_out_pos;
                for (uint32_t k = 0; k < nf; k++) {
                    webm_record_contig_sample(s, (uint32_t)flen, dur);
                    s->webm_pkt_out_pos += flen;
                }
                s->webm_pkt_out_pos = save_pos;
                if (s->webm_blk_len > hdr_end + 1u) {
                    size_t pre = s->webm_blk_len - (hdr_end + 1u);
                    s->webm_pkt_write(s->webm_pkt_ctx, s->webm_blk + hdr_end + 1u, pre);
                    s->webm_pkt_out_pos += (uint64_t)pre;
                }
                s->webm_emit_payload = true;
            }
        } else {
            for (uint32_t k = 0; k < nf && s->sample_count < AU_MP4_MAX_SAMPLES; k++) {
                uint64_t poff = s->webm_blk_start + (uint64_t)(hdr_end + 1u) + flen * k;
                if (poff <= 0xFFFFFFFFu && flen > 0) {
                    append_u32_be(&s->chunk_offs, (uint32_t)poff);
                    append_u32_be(&s->chunk_counts, 1u);
                    append_u32_be(&s->sample_sizes, (uint32_t)flen);
                    append_sample_dur(s, dur);
                    s->sample_count++;
                }
            }
        }
    }
}

static AuMp4ScanStatus webm_feed(AuMp4MoovScan *s, const uint8_t *data, size_t len)
{
    size_t i = 0;
    while (i < len) {
        if (s->webm_state == W_ID) {
            uint8_t b = data[i++];
            s->pos++;
            if (s->webm_vint_len == 0) {
                size_t w = ebml_vint_width(b, 4);
                if (w == 0) {
                    set_err(s, "Malformed WebM element ID");
                    return AU_MP4_ERROR;
                }
                s->webm_vint_need = w;
            }
            s->webm_vint[s->webm_vint_len++] = b;
            if (s->webm_vint_len == s->webm_vint_need) {
                uint32_t id = 0;
                for (size_t j = 0; j < s->webm_vint_len; j++)
                    id = (id << 8) | s->webm_vint[j];
                s->webm_elem_id = id;
                s->webm_vint_len = 0;
                s->webm_vint_need = 0;
                s->webm_state = W_SIZE;
            }
        } else if (s->webm_state == W_SIZE) {
            uint8_t b = data[i++];
            s->pos++;
            if (s->webm_vint_len == 0) {
                size_t w = ebml_vint_width(b, 8);
                if (w == 0) {
                    set_err(s, "Malformed WebM element size");
                    return AU_MP4_ERROR;
                }
                s->webm_vint_need = w;
            }
            s->webm_vint[s->webm_vint_len++] = b;
            if (s->webm_vint_len == s->webm_vint_need) {
                size_t w = s->webm_vint_len;
                uint8_t mask = (uint8_t)((1u << (8u - w)) - 1u);
                uint64_t sz = (uint64_t)(s->webm_vint[0] & mask);
                uint64_t all_ones = (uint64_t)mask;
                for (size_t j = 1; j < w; j++) {
                    sz = (sz << 8) | s->webm_vint[j];
                    all_ones = (all_ones << 8) | 0xFFu;
                }
                bool unknown = (sz == all_ones);
                s->webm_elem_size = unknown ? 0 : sz;
                s->webm_elem_rem = s->webm_elem_size;
                s->webm_vint_len = 0;
                s->webm_vint_need = 0;

                if (s->webm_elem_id == 0xAEu) { /* TrackEntry */
                    webm_commit_track(s);
                    s->webm_cur_track = 0;
                    s->webm_cur_type = 0;
                    s->webm_cur_is_opus = false;
                    s->webm_cur_priv_len = 0;
                    s->webm_cur_ch = 0;
                } else if (s->webm_elem_id == 0x1F43B675u) { /* Cluster */
                    webm_commit_track(s);
                }

                if (webm_is_master(s->webm_elem_id)) {
                    s->webm_state = W_ID;
                } else if (unknown) {
                    set_err(s, "Unknown-size WebM leaf element");
                    return AU_MP4_ERROR;
                } else if (s->webm_elem_size == 0) {
                    s->webm_state = W_ID;
                } else if ((s->webm_elem_id == 0xA3u || s->webm_elem_id == 0xA1u) && s->webm_opus_track != 0) {
                    s->webm_blk_len = 0;
                    s->webm_blk_start = s->pos;
                    s->webm_state = W_BLK_HDR;
                } else if (webm_is_wanted_leaf(s->webm_elem_id) && s->webm_elem_size <= sizeof(s->webm_leaf)) {
                    s->webm_leaf_len = 0;
                    s->webm_state = W_LEAF;
                } else {
                    s->webm_state = W_SKIP;
                }
            }
        } else if (s->webm_state == W_LEAF) {
            size_t avail = len - i;
            size_t take = (uint64_t)avail < s->webm_elem_rem ? avail : (size_t)s->webm_elem_rem;
            memcpy(s->webm_leaf + s->webm_leaf_len, data + i, take);
            s->webm_leaf_len += take;
            s->webm_elem_rem -= take;
            s->pos += take;
            i += take;
            if (s->webm_elem_rem == 0) {
                webm_handle_leaf(s);
                s->webm_state = W_ID;
            }
        } else if (s->webm_state == W_BLK_HDR) {
            size_t want_hdr = s->webm_elem_size < sizeof(s->webm_blk) ? (size_t)s->webm_elem_size : sizeof(s->webm_blk);
            size_t need = want_hdr - s->webm_blk_len;
            size_t avail = len - i;
            size_t take = avail < need ? avail : need;
            memcpy(s->webm_blk + s->webm_blk_len, data + i, take);
            s->webm_blk_len += take;
            s->webm_elem_rem -= take;
            s->pos += take;
            i += take;
            if (s->webm_blk_len >= want_hdr) {
                webm_handle_block_hdr(s);
                if (s->webm_elem_rem > 0)
                    s->webm_state = (s->webm_emit_payload && s->webm_pkt_write) ? W_BLK_PAY : W_SKIP;
                else {
                    s->webm_emit_payload = false;
                    s->webm_state = W_ID;
                }
            }
        } else if (s->webm_state == W_BLK_PAY) {
            uint64_t avail = (uint64_t)(len - i);
            size_t take = avail < s->webm_elem_rem ? (size_t)avail : (size_t)s->webm_elem_rem;
            if (s->webm_pkt_write && take > 0) {
                s->webm_pkt_write(s->webm_pkt_ctx, data + i, take);
                s->webm_pkt_out_pos += (uint64_t)take;
            }
            s->webm_elem_rem -= take;
            s->pos += take;
            i += take;
            if (s->webm_elem_rem == 0) {
                s->webm_emit_payload = false;
                s->webm_state = W_ID;
            }
        } else if (s->webm_state == W_SKIP) {
            uint64_t avail = (uint64_t)(len - i);
            size_t take = avail < s->webm_elem_rem ? (size_t)avail : (size_t)s->webm_elem_rem;
            s->webm_elem_rem -= take;
            s->pos += take;
            i += take;
            if (s->webm_elem_rem == 0)
                s->webm_state = W_ID;
        }
    }
    return AU_MP4_MORE;
}

/* Synthesizes a complete QuickTime/MP4 'moov' box for a scanned WebM Opus stream.
 * au_mp4_build_ref_mov() then rewrites 'dref' -> 'url ' and 'Opus' -> QuickTime v1. */
static bool webm_finalize_moov(AuMp4MoovScan *s)
{
    webm_commit_track(s);
    if (s->webm_opus_track == 0 || s->sample_count == 0)
        return false;

    uint8_t ch = (uint8_t)(s->webm_opus_ch ? s->webm_opus_ch : 2u);
    uint16_t pre_skip = 312u;
    uint32_t in_rate = 48000u;
    uint16_t out_gain = 0u;
    uint8_t mapping = 0u;
    if (s->webm_opus_priv_len >= 19 && memcmp(s->webm_opus_priv, "OpusHead", 8) == 0) {
        ch = s->webm_opus_priv[9];
        pre_skip = rd16_le(s->webm_opus_priv + 10);
        in_rate = rd32_le(s->webm_opus_priv + 12);
        out_gain = rd16_le(s->webm_opus_priv + 16);
        mapping = s->webm_opus_priv[18];
    }
    if (ch < 1)
        ch = 1;
    if (ch > 2)
        ch = 2;

    uint32_t md_dur = (s->total_dur > 0xFFFFFFFFu) ? 0xFFFFFFFFu : (uint32_t)s->total_dur;
    uint64_t mv_dur64 = (s->total_dur * 1000u) / 48000u;
    uint32_t mv_dur = (mv_dur64 > 0xFFFFFFFFu) ? 0xFFFFFFFFu : (uint32_t)mv_dur64;

    /* Build stbl */
    AuBuf stbl;
    au_buf_init(&stbl);
    append_u32_be(&stbl, 0);
    au_buf_append(&stbl, "stbl", 4);

    /* stsd -> ISO 'Opus' v0 (36 B) + 'dOps' (19 B) = 55 B entry; stsd = 16 + 55 = 71 B */
    append_u32_be(&stbl, 71u);
    au_buf_append(&stbl, "stsd", 4);
    append_u32_be(&stbl, 0);
    append_u32_be(&stbl, 1u);
    append_u32_be(&stbl, 55u);
    au_buf_append(&stbl, "Opus", 4);
    append_u32_be(&stbl, 0);
    append_u16_be(&stbl, 0);
    append_u16_be(&stbl, 1u);      /* data_ref_index */
    append_u32_be(&stbl, 0);
    append_u32_be(&stbl, 0);
    append_u16_be(&stbl, ch);
    append_u16_be(&stbl, 16u);
    append_u32_be(&stbl, 0);
    append_u32_be(&stbl, 48000u << 16);
    /* dOps box (19 B) */
    append_u32_be(&stbl, 19u);
    au_buf_append(&stbl, "dOps", 4);
    au_buf_putc(&stbl, 0);         /* version */
    au_buf_putc(&stbl, (char)ch);
    append_u16_be(&stbl, pre_skip);
    append_u32_be(&stbl, in_rate);
    append_u16_be(&stbl, out_gain);
    au_buf_putc(&stbl, (char)mapping);

    emit_stbl_tables(s, &stbl);
    wr32((uint8_t *)stbl.data, (uint32_t)stbl.len);

    /* Build minf: smhd(16) + dinf(36) + stbl */
    AuBuf minf;
    au_buf_init(&minf);
    append_u32_be(&minf, 0);
    au_buf_append(&minf, "minf", 4);
    /* smhd */
    append_u32_be(&minf, 16u);
    au_buf_append(&minf, "smhd", 4);
    append_u32_be(&minf, 0);
    append_u32_be(&minf, 0);
    /* dinf -> dref (replaced by au_mp4_build_ref_mov) */
    append_u32_be(&minf, 36u);
    au_buf_append(&minf, "dinf", 4);
    append_u32_be(&minf, 28u);
    au_buf_append(&minf, "dref", 4);
    append_u32_be(&minf, 0);
    append_u32_be(&minf, 1u);
    append_u32_be(&minf, 12u);
    au_buf_append(&minf, "url ", 4);
    append_u32_be(&minf, 1u);
    au_buf_append(&minf, stbl.data, stbl.len);
    au_buf_free(&stbl);
    wr32((uint8_t *)minf.data, (uint32_t)minf.len);

    /* Build mdia: mdhd(32) + hdlr(33) + minf */
    AuBuf mdia;
    au_buf_init(&mdia);
    append_u32_be(&mdia, 0);
    au_buf_append(&mdia, "mdia", 4);
    /* mdhd v0 */
    append_u32_be(&mdia, 32u);
    au_buf_append(&mdia, "mdhd", 4);
    append_u32_be(&mdia, 0);
    append_u32_be(&mdia, 0);
    append_u32_be(&mdia, 0);
    append_u32_be(&mdia, 48000u);
    append_u32_be(&mdia, md_dur);
    append_u32_be(&mdia, 0x55C40000u); /* und language */
    /* hdlr (QuickTime mhlr/soun) */
    append_u32_be(&mdia, 33u);
    au_buf_append(&mdia, "hdlr", 4);
    append_u32_be(&mdia, 0);
    au_buf_append(&mdia, "mhlr", 4);
    au_buf_append(&mdia, "soun", 4);
    append_u32_be(&mdia, 0);
    append_u32_be(&mdia, 0);
    append_u32_be(&mdia, 0);
    au_buf_putc(&mdia, 0);
    au_buf_append(&mdia, minf.data, minf.len);
    au_buf_free(&minf);
    wr32((uint8_t *)mdia.data, (uint32_t)mdia.len);

    /* Build trak: tkhd(92) + mdia */
    AuBuf trak;
    au_buf_init(&trak);
    append_u32_be(&trak, 0);
    au_buf_append(&trak, "trak", 4);
    append_u32_be(&trak, 92u);
    au_buf_append(&trak, "tkhd", 4);
    append_u32_be(&trak, 0x00000003u); /* enabled | in_movie */
    append_u32_be(&trak, 0);
    append_u32_be(&trak, 0);
    append_u32_be(&trak, 1u);          /* track_id */
    append_u32_be(&trak, 0);
    append_u32_be(&trak, mv_dur);
    append_u32_be(&trak, 0);
    append_u32_be(&trak, 0);
    append_u16_be(&trak, 0);           /* layer */
    append_u16_be(&trak, 0);           /* alt group */
    append_u16_be(&trak, 0x0100u);     /* volume 1.0 */
    append_u16_be(&trak, 0);
    /* unity matrix */
    append_u32_be(&trak, 0x00010000u);
    append_u32_be(&trak, 0);
    append_u32_be(&trak, 0);
    append_u32_be(&trak, 0);
    append_u32_be(&trak, 0x00010000u);
    append_u32_be(&trak, 0);
    append_u32_be(&trak, 0);
    append_u32_be(&trak, 0);
    append_u32_be(&trak, 0x40000000u);
    append_u32_be(&trak, 0);           /* width */
    append_u32_be(&trak, 0);           /* height */
    au_buf_append(&trak, mdia.data, mdia.len);
    au_buf_free(&mdia);
    wr32((uint8_t *)trak.data, (uint32_t)trak.len);

    /* Build moov: mvhd(108) + trak */
    AuBuf moov;
    au_buf_init(&moov);
    append_u32_be(&moov, 0);
    au_buf_append(&moov, "moov", 4);
    append_u32_be(&moov, 108u);
    au_buf_append(&moov, "mvhd", 4);
    append_u32_be(&moov, 0);
    append_u32_be(&moov, 0);
    append_u32_be(&moov, 0);
    append_u32_be(&moov, 1000u);       /* timescale */
    append_u32_be(&moov, mv_dur);
    append_u32_be(&moov, 0x00010000u); /* rate 1.0 */
    append_u16_be(&moov, 0x0100u);     /* volume 1.0 */
    append_u16_be(&moov, 0);
    append_u32_be(&moov, 0);
    append_u32_be(&moov, 0);
    append_u32_be(&moov, 0x00010000u);
    append_u32_be(&moov, 0);
    append_u32_be(&moov, 0);
    append_u32_be(&moov, 0);
    append_u32_be(&moov, 0x00010000u);
    append_u32_be(&moov, 0);
    append_u32_be(&moov, 0);
    append_u32_be(&moov, 0);
    append_u32_be(&moov, 0x40000000u);
    for (int k = 0; k < 6; k++)
        append_u32_be(&moov, 0);
    append_u32_be(&moov, 2u);          /* next_track_id */
    au_buf_append(&moov, trak.data, trak.len);
    au_buf_free(&trak);
    wr32((uint8_t *)moov.data, (uint32_t)moov.len);

    au_buf_free(&s->moov);
    s->moov = moov;
    return true;
}

void au_mp4_scan_init(AuMp4MoovScan *s, uint64_t start_pos)
{
    memset(s, 0, sizeof *s);
    au_buf_init(&s->moov);
    au_buf_init(&s->frag);
    au_buf_init(&s->chunk_offs);
    au_buf_init(&s->chunk_counts);
    au_buf_init(&s->sample_sizes);
    au_buf_init(&s->stts_runs);
    s->pos = start_pos;
    s->hdr_need = 8;
    s->state = ST_HDR;
}

void au_mp4_scan_seek(AuMp4MoovScan *s, uint64_t range_start)
{
    s->pos = range_start;
    s->box_end = 0;
    s->next_offset = 0;
    s->hdr_len = 0;
    s->hdr_need = 8;
    s->frag.len = 0;
    s->frag_target = 0;
    if (!s->dash_mode) {
        s->moov_target = 0;
        s->moov.len = 0;
    }
    s->state = ST_HDR;
    s->error[0] = 0;
}

void au_mp4_scan_free(AuMp4MoovScan *s)
{
    if (!s)
        return;
    au_buf_free(&s->moov);
    au_buf_free(&s->frag);
    au_buf_free(&s->chunk_offs);
    au_buf_free(&s->chunk_counts);
    au_buf_free(&s->sample_sizes);
    au_buf_free(&s->stts_runs);
    memset(s, 0, sizeof *s);
}

AuMp4ScanStatus au_mp4_scan_feed(AuMp4MoovScan *s, const uint8_t *data, size_t len)
{
    if (s->state == ST_DONE)
        return AU_MP4_HAVE_MOOV;
    if (s->state == ST_ERR)
        return AU_MP4_ERROR;
    if (s->state == ST_WEBM)
        return webm_feed(s, data, len);

    size_t i = 0;
    while (i < len) {
        if (s->state == ST_HDR) {
            size_t want = s->hdr_need - s->hdr_len;
            size_t take = (len - i) < want ? (len - i) : want;
            memcpy(s->hdr + s->hdr_len, data + i, take);
            s->hdr_len += take;
            s->pos += take;
            i += take;

            /* Auto-detect WebM / Matroska EBML header (1A 45 DF A3) at offset 0. */
            if (s->boxes_seen == 0 && s->hdr_len >= 4 && s->hdr[0] == 0x1Au && s->hdr[1] == 0x45u &&
                s->hdr[2] == 0xDFu && s->hdr[3] == 0xA3u) {
                uint8_t saved[16];
                size_t saved_n = s->hdr_len;
                memcpy(saved, s->hdr, saved_n);
                s->webm_mode = true;
                s->state = ST_WEBM;
                s->webm_state = W_ID;
                s->pos -= saved_n;
                AuMp4ScanStatus wst = webm_feed(s, saved, saved_n);
                if (wst != AU_MP4_MORE)
                    return wst;
                if (i < len)
                    return webm_feed(s, data + i, len - i);
                return AU_MP4_MORE;
            }

            if (s->hdr_len < s->hdr_need)
                continue;

            uint32_t sz32 = rd32(s->hdr);
            if (sz32 == 1 && s->hdr_need == 8) {
                s->hdr_need = 16;
                continue;
            }

            s->boxes_seen++;
            if (s->boxes_seen > AU_MP4_MAX_TOP_BOXES) {
                set_err(s, "Too many top-level MP4 boxes");
                return AU_MP4_ERROR;
            }
            if (s->boxes_seen == 1 && !is_plausible_first_box(s->hdr + 4)) {
                set_err(s, "Not an MP4, MOV, or WebM stream");
                return AU_MP4_ERROR;
            }

            uint64_t box_size = 0;
            uint64_t box_start = s->pos - (uint64_t)s->hdr_need;
            if (sz32 == 1) {
                box_size = rd64(s->hdr + 8);
                if (box_size < 16) {
                    set_err(s, "Malformed 64-bit MP4 box size");
                    return AU_MP4_ERROR;
                }
            } else if (sz32 == 0) {
                /* Box extends to EOF. */
                box_size = 0;
            } else {
                if (sz32 < 8) {
                    set_err(s, "Malformed MP4 box size");
                    return AU_MP4_ERROR;
                }
                box_size = (uint64_t)sz32;
            }

            if (is_type(s->hdr + 4, "moov") && !s->dash_mode) {
                if (box_size > (uint64_t)AU_MP4_MAX_MOOV) {
                    set_err(s, "Movie index ('moov') exceeds 8 MB limit");
                    return AU_MP4_ERROR;
                }
                s->moov.len = 0;
                au_buf_append(&s->moov, s->hdr, s->hdr_need);
                s->moov_target = box_size;
                s->state = ST_MOOV;
                if (box_size != 0 && (uint64_t)s->moov.len >= box_size) {
                    if (dash_detect_init_moov(s)) {
                        s->state = ST_HDR;
                        s->hdr_len = 0;
                        s->hdr_need = 8;
                        continue;
                    }
                    s->state = ST_DONE;
                    return AU_MP4_HAVE_MOOV;
                }
                continue;
            }

            if (s->dash_mode && is_type(s->hdr + 4, "moof")) {
                if (box_size == 0 || box_size > (uint64_t)AU_MP4_MAX_MOOF) {
                    set_err(s, "DASH fragment ('moof') exceeds 512 KB limit");
                    return AU_MP4_ERROR;
                }
                s->frag.len = 0;
                au_buf_append(&s->frag, s->hdr, s->hdr_need);
                s->frag_pos = box_start;
                s->frag_target = box_size;
                s->state = ST_MOOF;
                if ((uint64_t)s->frag.len >= box_size) {
                    dash_parse_moof(s);
                    s->state = ST_HDR;
                    s->hdr_len = 0;
                    s->hdr_need = 8;
                }
                continue;
            }

            if (box_size == 0) {
                if (s->dash_mode && s->sample_count > 0 && dash_finalize_moov(s)) {
                    s->state = ST_DONE;
                    return AU_MP4_HAVE_MOOV;
                }
                set_err(s, "Movie index ('moov') not found before end of stream");
                return AU_MP4_ERROR;
            }
            if (box_start > UINT64_MAX - box_size) {
                set_err(s, "MP4 box offset overflow");
                return AU_MP4_ERROR;
            }
            uint64_t end = box_start + box_size;
            uint64_t remain = end - s->pos;

            /* If in DASH mode and this box reaches EOF, finalize right away! */
            if (s->dash_mode && s->total_size > 0 && end >= s->total_size && s->sample_count > 0) {
                if (dash_finalize_moov(s)) {
                    s->state = ST_DONE;
                    return AU_MP4_HAVE_MOOV;
                }
            }

            /* Jump over mdat (>16 KB) or any large non-moov box via HTTP Range. */
            if ((is_type(s->hdr + 4, "mdat") && remain > 16384u) || remain > (uint64_t)AU_MP4_SKIP_MAX) {
                s->next_offset = end;
                s->hdr_len = 0;
                s->hdr_need = 8;
                return AU_MP4_NEED_RANGE;
            }

            s->box_end = end;
            s->hdr_len = 0;
            s->hdr_need = 8;
            if (remain == 0) {
                s->state = ST_HDR;
            } else {
                s->state = ST_SKIP;
            }
        } else if (s->state == ST_SKIP) {
            uint64_t remain = s->box_end - s->pos;
            uint64_t avail = (uint64_t)(len - i);
            size_t take = avail < remain ? (size_t)avail : (size_t)remain;
            s->pos += take;
            i += take;
            if (s->pos >= s->box_end) {
                s->state = ST_HDR;
                s->hdr_len = 0;
                s->hdr_need = 8;
            }
        } else if (s->state == ST_MOOV) {
            size_t avail = len - i;
            size_t take = avail;
            if (s->moov_target != 0) {
                size_t need = (size_t)(s->moov_target - (uint64_t)s->moov.len);
                if (take > need)
                    take = need;
            } else if (s->moov.len + take > (size_t)AU_MP4_MAX_MOOV) {
                set_err(s, "Movie index ('moov') exceeds 8 MB limit");
                return AU_MP4_ERROR;
            }
            au_buf_append(&s->moov, data + i, take);
            s->pos += take;
            i += take;
            if (s->moov_target != 0 && (uint64_t)s->moov.len >= s->moov_target) {
                if (dash_detect_init_moov(s)) {
                    s->state = ST_HDR;
                    s->hdr_len = 0;
                    s->hdr_need = 8;
                    continue;
                }
                s->state = ST_DONE;
                return AU_MP4_HAVE_MOOV;
            }
        } else if (s->state == ST_MOOF) {
            size_t avail = len - i;
            size_t need = (size_t)(s->frag_target - (uint64_t)s->frag.len);
            size_t take = avail < need ? avail : need;
            au_buf_append(&s->frag, data + i, take);
            s->pos += take;
            i += take;
            if ((uint64_t)s->frag.len >= s->frag_target) {
                dash_parse_moof(s);
                s->state = ST_HDR;
                s->hdr_len = 0;
                s->hdr_need = 8;
            }
        }
    }
    return AU_MP4_MORE;
}

AuMp4ScanStatus au_mp4_scan_eof(AuMp4MoovScan *s)
{
    if (s->state == ST_DONE)
        return AU_MP4_HAVE_MOOV;
    if (s->webm_mode) {
        if (webm_finalize_moov(s)) {
            s->state = ST_DONE;
            return AU_MP4_HAVE_MOOV;
        }
        set_err(s, "No Opus audio track found in WebM stream");
        return AU_MP4_ERROR;
    }
    if (s->dash_mode) {
        if (dash_finalize_moov(s)) {
            s->state = ST_DONE;
            return AU_MP4_HAVE_MOOV;
        }
        set_err(s, "No media fragments found in DASH stream");
        return AU_MP4_ERROR;
    }
    if (s->state == ST_MOOV && s->moov_target == 0 && s->moov.len >= 8) {
        /* Patch size=0 header to exact byte length. */
        if (s->moov.len <= 0xFFFFFFFFu) {
            wr32((uint8_t *)s->moov.data, (uint32_t)s->moov.len);
            s->state = ST_DONE;
            return AU_MP4_HAVE_MOOV;
        }
    }
    set_err(s, "Movie index ('moov') not found");
    return AU_MP4_ERROR;
}

/* ---- Reference movie rewriter ---- */

static bool box_at(const uint8_t *b, size_t off, size_t end, size_t *hdr_len, size_t *box_len)
{
    if (off + 8 > end)
        return false;
    uint32_t n32 = rd32(b + off);
    size_t h = 8;
    size_t n = 0;
    if (n32 == 1) {
        if (off + 16 > end)
            return false;
        if (rd32(b + off + 8) != 0)
            return false; /* >4 GB inside moov: refuse */
        n = (size_t)rd32(b + off + 12);
        h = 16;
    } else if (n32 == 0) {
        n = end - off;
    } else {
        n = (size_t)n32;
    }
    if (n < h || n > end - off)
        return false;
    *hdr_len = h;
    *box_len = n;
    return true;
}

static void put_bytes(uint8_t *out, size_t *at, const void *src, size_t n)
{
    if (out && n > 0)
        memcpy(out + *at, src, n);
    *at += n;
}

static void put32(uint8_t *out, size_t *at, uint32_t v)
{
    if (out)
        wr32(out + *at, v);
    *at += 4;
}

static void put16(uint8_t *out, size_t *at, uint16_t v)
{
    if (out)
        wr16(out + *at, v);
    *at += 2;
}

static void put_type(uint8_t *out, size_t *at, const char t[4])
{
    put_bytes(out, at, t, 4);
}

/* MPEG-4 sampling frequency index table (ISO/IEC 14496-3). */
static const uint32_t kAacSampleRates[13] = {
    96000u, 88200u, 64000u, 48000u, 44100u, 32000u, 24000u, 22050u, 16000u, 12000u, 11025u, 8000u, 7350u
};

/* Parses an MPEG-4 descriptor tag + 7-bit expandable length at in[off..end).
 * Advances *off to the descriptor's payload and sets *pay_len. */
static bool read_mp4_desc(const uint8_t *in, size_t end, size_t *off, uint8_t *tag, size_t *pay_len)
{
    if (*off + 2 > end)
        return false;
    *tag = in[(*off)++];
    size_t len = 0;
    for (int i = 0; i < 4; i++) {
        if (*off >= end)
            return false;
        uint8_t b = in[(*off)++];
        len = (len << 7) | (size_t)(b & 0x7Fu);
        if (!(b & 0x80u))
            break;
    }
    if (len > end - *off)
        return false;
    *pay_len = len;
    return true;
}

/* QuickTime 6.0.3 (2002) predates HE-AAC / SBR (audioObjectType 5 or 29) and
 * produces silence when esds advertises AOT=5. Because HE-AAC frames carry a
 * backwards-compatible AAC-LC core (half sample rate, 1024 core samples per
 * frame), rewriting the esds DecoderSpecificInfo down to 2-byte AAC-LC (AOT=2)
 * lets QuickTime 6 decode the AAC-LC core natively.
 *
 * Returns rewritten esds length (always 39 bytes) into out_esds[39] and sets
 * *core_sr_hz when an explicit HE-AAC config was downgraded; returns 0 if esds
 * should be kept verbatim. */
static size_t maybe_downgrade_heaac_esds(const uint8_t *esds, size_t esds_len, uint8_t out_esds[39],
                                         uint32_t *core_sr_hz)
{
    if (esds_len < 20)
        return 0;
    size_t off = 12; /* box header(8) + version/flags(4) */
    uint8_t tag = 0;
    size_t es_len = 0;
    if (!read_mp4_desc(esds, esds_len, &off, &tag, &es_len) || tag != 0x03)
        return 0;
    size_t es_end = off + es_len;
    if (off + 3 > es_end)
        return 0;
    uint16_t es_id = rd16(esds + off);
    uint8_t es_flags = esds[off + 2];
    off += 3;
    if (es_flags & 0x80u) { /* streamDependenceFlag */
        if (off + 2 > es_end)
            return 0;
        off += 2;
    }
    if (es_flags & 0x40u) { /* URL_Flag */
        if (off + 1 > es_end)
            return 0;
        size_t ulen = esds[off++];
        if (off + ulen > es_end)
            return 0;
        off += ulen;
    }
    if (es_flags & 0x20u) { /* OCRstreamFlag */
        if (off + 2 > es_end)
            return 0;
        off += 2;
    }

    size_t dcd_len = 0;
    if (!read_mp4_desc(esds, es_end, &off, &tag, &dcd_len) || tag != 0x04)
        return 0;
    size_t dcd_end = off + dcd_len;
    if (off + 13 > dcd_end)
        return 0;
    uint8_t obj_type_ind = esds[off];
    if (obj_type_ind != 0x40) /* MPEG-4 Audio */
        return 0;
    uint32_t max_br = rd32(esds + off + 5);
    uint32_t avg_br = rd32(esds + off + 9);
    off += 13;

    size_t dsi_len = 0;
    if (!read_mp4_desc(esds, dcd_end, &off, &tag, &dsi_len) || tag != 0x05)
        return 0;
    const uint8_t *asc = esds + off;

    uint8_t aot = (dsi_len >= 1) ? (uint8_t)(asc[0] >> 3) : 0;
    uint8_t core_sr_idx = 0;
    uint8_t chan_cfg = 0;
    bool downgrade = false;

    if ((aot == 5 || aot == 29) && dsi_len >= 3) {
        /* Explicit hierarchical SBR / PS: AOT(5) core_sr(4) chan(4) ext_sr(4) ext_aot(5). */
        core_sr_idx = (uint8_t)(((asc[0] & 0x07u) << 1) | (asc[1] >> 7));
        chan_cfg = (uint8_t)((asc[1] >> 3) & 0x0Fu);
        uint8_t ext_aot = (uint8_t)((asc[2] >> 2) & 0x1Fu);
        if (ext_aot == 2 && core_sr_idx < 13 && chan_cfg >= 1 && chan_cfg <= 7)
            downgrade = true;
    } else if (aot == 2 && dsi_len >= 5) {
        /* Explicit backwards-compatible SBR: 2-byte AAC-LC + 11-bit 0x2b7 sync + 5-bit AOT=5 + sbrPresent=1. */
        if (asc[2] == 0x56 && asc[3] == 0xE5 && (asc[4] & 0x80u)) {
            core_sr_idx = (uint8_t)(((asc[0] & 0x07u) << 1) | (asc[1] >> 7));
            chan_cfg = (uint8_t)((asc[1] >> 3) & 0x0Fu);
            if (core_sr_idx < 13 && chan_cfg >= 1 && chan_cfg <= 7)
                downgrade = true;
        }
    }

    if (!downgrade)
        return 0;

    uint8_t asc0 = (uint8_t)((2u << 3) | (core_sr_idx >> 1));
    uint8_t asc1 = (uint8_t)(((core_sr_idx & 1u) << 7) | (chan_cfg << 3));

    /* Emit clean 39-byte esds box with 2-byte AAC-LC AudioSpecificConfig. */
    size_t at = 0;
    put32(out_esds, &at, 39);
    put_type(out_esds, &at, "esds");
    put32(out_esds, &at, 0);          /* version + flags */
    out_esds[at++] = 0x03;            /* ES_DescrTag */
    out_esds[at++] = 25;              /* ES payload length */
    put16(out_esds, &at, es_id ? es_id : 2);
    out_esds[at++] = 0x00;            /* flags */
    out_esds[at++] = 0x04;            /* DecoderConfigDescrTag */
    out_esds[at++] = 17;              /* DCD payload length */
    out_esds[at++] = 0x40;            /* MPEG-4 Audio */
    out_esds[at++] = 0x15;            /* AudioStream */
    out_esds[at++] = 0x00;
    out_esds[at++] = 0x00;
    out_esds[at++] = 0x00;            /* bufferSizeDB */
    put32(out_esds, &at, max_br ? max_br : 64000u);
    put32(out_esds, &at, avg_br ? avg_br : 48000u);
    out_esds[at++] = 0x05;            /* DecSpecificInfoTag */
    out_esds[at++] = 2;               /* 2-byte AAC-LC ASC */
    out_esds[at++] = asc0;
    out_esds[at++] = asc1;
    out_esds[at++] = 0x06;            /* SLConfigDescrTag */
    out_esds[at++] = 1;
    out_esds[at++] = 0x02;

    if (core_sr_hz)
        *core_sr_hz = kAacSampleRates[core_sr_idx];
    return at;
}

/* Converts an ISO version-0 'mp4a' sample entry into QuickTime's version-1
 * layout with a 'wave' atom wrapping 'frma' + 'mp4a' + 'esds' + terminator.
 * Also downgrades explicit HE-AAC (AOT=5/29) esds to its AAC-LC core so
 * QuickTime 6.0.3 decodes it with sound.
 * Returns emitted byte count, or 0 if it should be copied verbatim. */
static size_t emit_qt_audio_entry(const uint8_t *old, size_t old_len, uint8_t *out, size_t at0, uint32_t *heaac_core_sr)
{
    if (heaac_core_sr)
        *heaac_core_sr = 0;
    if (old_len < 36)
        return 0;
    if (rd16(old + 16) != 0)
        return 0; /* already version 1+ */

    const uint8_t *esds = NULL;
    size_t esds_len = 0;
    size_t off = 36;
    while (off + 8 <= old_len) {
        uint32_t sz = rd32(old + off);
        if (sz < 8 || (size_t)sz > old_len - off)
            break;
        if (is_type(old + off + 4, "esds")) {
            esds = old + off;
            esds_len = (size_t)sz;
        }
        off += (size_t)sz;
    }
    if (!esds)
        return 0;

    uint8_t lc_esds[39];
    uint32_t core_sr = 0;
    size_t lc_len = maybe_downgrade_heaac_esds(esds, esds_len, lc_esds, &core_sr);
    if (lc_len > 0) {
        esds = lc_esds;
        esds_len = lc_len;
        if (heaac_core_sr)
            *heaac_core_sr = core_sr;
    }

    /* wave = header(8) + frma(12) + mp4a(12) + esds + terminator(8) */
    size_t wave_len = 8u + 12u + 12u + esds_len + 8u;
    size_t new_len = 8u + 6u + 2u + 2u + 2u + 4u + 2u + 2u + 2u + 2u + 4u + 16u + wave_len;
    if (new_len > 0xFFFFFFFFu || wave_len > 0xFFFFFFFFu)
        return 0;

    size_t at = at0;
    put32(out, &at, (uint32_t)new_len);
    put_type(out, &at, "mp4a");
    put32(out, &at, 0);
    put16(out, &at, 0);                 /* reserved[6] */
    put_bytes(out, &at, old + 14, 2);   /* data ref index */
    put16(out, &at, 1);                 /* version 1 */
    put16(out, &at, 0);                 /* revision */
    put32(out, &at, 0);                 /* vendor */
    put_bytes(out, &at, old + 24, 2);   /* channels */
    put_bytes(out, &at, old + 26, 2);   /* sample size */
    put16(out, &at, AU_MP4_VAR_COMP);
    put16(out, &at, 0);                 /* packet size */
    if (core_sr > 0 && core_sr <= 65535u)
        put32(out, &at, core_sr << 16); /* core sample rate (16.16 fixed) */
    else
        put_bytes(out, &at, old + 32, 4); /* sample rate (16.16 fixed) */
    put32(out, &at, AU_MP4_AAC_SPP);
    put32(out, &at, 0);                 /* bytesPerPacket */
    put32(out, &at, 0);                 /* bytesPerFrame */
    put32(out, &at, 2);                 /* bytesPerSample */
    put32(out, &at, (uint32_t)wave_len);
    put_type(out, &at, "wave");
    put32(out, &at, 12);
    put_type(out, &at, "frma");
    put_type(out, &at, "mp4a");
    put32(out, &at, 12);
    put_type(out, &at, "mp4a");
    put32(out, &at, 0);
    put_bytes(out, &at, esds, esds_len);
    put32(out, &at, 8);
    put32(out, &at, 0);                 /* terminator */

    return at - at0;
}

/* Converts an ISO/MOV 'Opus' sample entry into QuickTime 6's version-1 VBR
 * SoundDescription layout with compressionID = -2 (variableCompression),
 * 48000 Hz sample rate, 960 samplesPerPacket, and a 'wave' atom wrapping
 * 'frma'('Opus') + 'dOps' + terminator so our Opus 'sdec' receives dOps via
 * SoundComponentSetInfo(siDecompressionParams). */
static size_t emit_qt_opus_entry(const uint8_t *old, size_t old_len, uint8_t *out, size_t at0)
{
    if (old_len < 36)
        return 0;
    uint16_t ver = rd16(old + 16);
    size_t hdr_end = (ver == 0) ? 36u : (ver == 1 ? 52u : (ver == 2 ? 72u : 0u));
    if (hdr_end == 0 || hdr_end > old_len)
        return 0;

    const uint8_t *dops = NULL;
    size_t dops_len = 0;
    size_t off = hdr_end;
    while (off + 8 <= old_len) {
        uint32_t sz = rd32(old + off);
        if (sz < 8 || (size_t)sz > old_len - off)
            break;
        if (is_type(old + off + 4, "dOps")) {
            dops = old + off;
            dops_len = (size_t)sz;
            break;
        }
        if (is_type(old + off + 4, "wave")) {
            size_t woff = off + 8u;
            size_t wend = off + (size_t)sz;
            while (woff + 8u <= wend) {
                uint32_t wsz = rd32(old + woff);
                if (wsz < 8u || (size_t)wsz > wend - woff)
                    break;
                if (is_type(old + woff + 4, "dOps")) {
                    dops = old + woff;
                    dops_len = (size_t)wsz;
                    break;
                }
                woff += (size_t)wsz;
            }
            if (dops)
                break;
        }
        off += (size_t)sz;
    }

    uint16_t channels = rd16(old + 24);
    if (dops && dops_len >= 19u) {
        uint8_t dch = dops[9];
        if (dch >= 1 && dch <= 2)
            channels = (uint16_t)dch;
    }
    if (channels < 1)
        channels = 1;
    if (channels > 2)
        channels = 2;

    /* wave = header(8) + frma(12) + [dOps] + terminator(8) */
    size_t wave_len = 8u + 12u + dops_len + 8u;
    size_t new_len = 52u + wave_len;
    if (new_len > 0xFFFFFFFFu || wave_len > 0xFFFFFFFFu)
        return 0;

    size_t at = at0;
    put32(out, &at, (uint32_t)new_len);
    put_type(out, &at, "Opus");
    put32(out, &at, 0);
    put16(out, &at, 0);                 /* reserved[6] */
    put_bytes(out, &at, old + 14, 2);   /* data ref index */
    put16(out, &at, 1);                 /* version 1 */
    put16(out, &at, 0);                 /* revision */
    put32(out, &at, 0);                 /* vendor */
    put16(out, &at, channels);          /* channels */
    put16(out, &at, 16);                /* sample size */
    put16(out, &at, AU_MP4_VAR_COMP);   /* compressionID = -2 (VBR) */
    put16(out, &at, 0);                 /* packet size */
    put32(out, &at, 48000u << 16);      /* sample rate = 48000.0 (16.16 fixed) */
    put32(out, &at, 960u);              /* samplesPerPacket (20 ms @ 48 kHz) */
    put32(out, &at, 0);                 /* bytesPerPacket (VBR) */
    put32(out, &at, 0);                 /* bytesPerFrame (VBR) */
    put32(out, &at, 2);                 /* bytesPerSample (16-bit PCM) */
    put32(out, &at, (uint32_t)wave_len);
    put_type(out, &at, "wave");
    put32(out, &at, 12);
    put_type(out, &at, "frma");
    put_type(out, &at, "Opus");
    if (dops && dops_len > 0)
        put_bytes(out, &at, dops, dops_len);
    put32(out, &at, 8);
    put32(out, &at, 0);                 /* terminator */

    return at - at0;
}

typedef struct Frame {
    size_t off;
    size_t end;
    size_t size_at; /* output offset of enclosing box's 4-byte size field */
    bool has_size;
} Frame;

#define AU_MP4_MAX_TRAKS 16

/* Iterative two-pass rewriter (out == NULL measures; out != NULL writes).
 * When url != NULL: builds a reference movie ('dref' -> remote http:// URL).
 * When url == NULL: builds a self-contained QuickTime 6 'moov' ('dref' ->
 * url flags=1) with all 'stco'/'co64' chunk offsets shifted by +chunk_off_delta. */
static bool rebuild_moov(const uint8_t *in, size_t start, size_t end, uint8_t *out, size_t *at, const char *url,
                         size_t url_len, uint64_t chunk_off_delta, AuMp4RefInfo *info,
                         uint32_t heaac_sr[AU_MP4_MAX_TRAKS], bool heaac_halved[AU_MP4_MAX_TRAKS])
{
    Frame stack[AU_MP4_MAX_NEST_DEPTH];
    int sp = 0;
    int trak_idx = -1;
    stack[0].off = start;
    stack[0].end = end;
    stack[0].size_at = 0;
    stack[0].has_size = false;

    while (sp >= 0) {
        Frame *f = &stack[sp];
        if (f->off + 8 > f->end) {
            if (f->has_size && out) {
                size_t box_sz = *at - f->size_at;
                if (box_sz > 0xFFFFFFFFu)
                    return false;
                wr32(out + f->size_at, (uint32_t)box_sz);
            }
            sp--;
            continue;
        }

        size_t h = 0, n = 0;
        if (!box_at(in, f->off, f->end, &h, &n))
            return false;

        const uint8_t *t = in + f->off + 4;
        size_t body_start = f->off + h;
        size_t box_end = f->off + n;
        f->off = box_end;

        if (is_type(t, "iods")) {
            if (!out && info)
                info->iods_dropped++;
            continue;
        }

        size_t size_at = *at;
        put32(out, at, 0); /* patched on exit */
        put_bytes(out, at, t, 4);

        if (is_container(t)) {
            if (is_type(t, "trak"))
                trak_idx++;
            if (sp + 1 >= AU_MP4_MAX_NEST_DEPTH)
                return false;
            sp++;
            stack[sp].off = body_start;
            stack[sp].end = box_end;
            stack[sp].size_at = size_at;
            stack[sp].has_size = true;
            continue;
        }

        if (is_type(t, "dref")) {
            if (url) {
                /* Reference movie: version/flags 0, count 1, 'url ' flags 0 + C-string URL */
                put32(out, at, 0);
                put32(out, at, 1);
                put32(out, at, (uint32_t)(12u + url_len + 1u));
                put_type(out, at, "url ");
                put32(out, at, 0);
                put_bytes(out, at, url, url_len);
                put_bytes(out, at, "", 1);
            } else {
                /* Self-contained QuickTime movie: version/flags 0, count 1, 'url ' flags 1 */
                put32(out, at, 0);
                put32(out, at, 1);
                put32(out, at, 12u);
                put_type(out, at, "url ");
                put32(out, at, 1u);
            }
            if (!out && info)
                info->dref_count++;
        } else if (!url && chunk_off_delta > 0 && is_type(t, "stco") && n - h >= 8) {
            size_t body_len = n - h;
            size_t body_out = *at;
            put_bytes(out, at, in + body_start, body_len);
            if (out) {
                uint32_t cnt = rd32(out + body_out + 4);
                size_t max_entries = (body_len - 8u) / 4u;
                if ((size_t)cnt > max_entries)
                    cnt = (uint32_t)max_entries;
                for (uint32_t i = 0; i < cnt; i++) {
                    size_t eoff = body_out + 8u + (size_t)i * 4u;
                    uint64_t v = (uint64_t)rd32(out + eoff) + chunk_off_delta;
                    if (v > 0xFFFFFFFFu)
                        return false;
                    wr32(out + eoff, (uint32_t)v);
                }
            }
        } else if (!url && chunk_off_delta > 0 && is_type(t, "co64") && n - h >= 8) {
            size_t body_len = n - h;
            size_t body_out = *at;
            put_bytes(out, at, in + body_start, body_len);
            if (out) {
                uint32_t cnt = rd32(out + body_out + 4);
                size_t max_entries = (body_len - 8u) / 8u;
                if ((size_t)cnt > max_entries)
                    cnt = (uint32_t)max_entries;
                for (uint32_t i = 0; i < cnt; i++) {
                    size_t eoff = body_out + 8u + (size_t)i * 8u;
                    uint64_t v = rd64(out + eoff) + chunk_off_delta;
                    wr32(out + eoff, (uint32_t)(v >> 32));
                    wr32(out + eoff + 4u, (uint32_t)(v & 0xFFFFFFFFu));
                }
            }
        } else if (is_type(t, "stsd") && n - h >= 8) {
            size_t e = body_start + 8;
            put_bytes(out, at, in + body_start, 8);
            while (e + 8 <= box_end) {
                size_t eh = 0, en = 0;
                if (!box_at(in, e, box_end, &eh, &en))
                    break;
                size_t w = 0;
                if (is_type(in + e + 4, "mp4a")) {
                    uint32_t core_sr = 0;
                    w = emit_qt_audio_entry(in + e, en, out, *at, &core_sr);
                    if (w > 0 && !out) {
                        if (info)
                            info->audio_converted++;
                        if (core_sr > 0) {
                            if (info)
                                info->heaac_downgraded++;
                            if (trak_idx >= 0 && trak_idx < AU_MP4_MAX_TRAKS)
                                heaac_sr[trak_idx] = core_sr;
                        }
                    }
                } else if (is_type(in + e + 4, "Opus")) {
                    w = emit_qt_opus_entry(in + e, en, out, *at);
                    if (w > 0 && !out && info)
                        info->audio_converted++;
                }
                if (w > 0)
                    *at += w;
                else
                    put_bytes(out, at, in + e, en);
                e += en;
            }
            if (e < box_end)
                put_bytes(out, at, in + e, box_end - e);
        } else if (is_type(t, "mdhd") && out && trak_idx >= 0 && trak_idx < AU_MP4_MAX_TRAKS &&
                   heaac_sr[trak_idx] > 0 && n - h >= 24) {
            /* If HE-AAC track mdhd uses the 2x SBR output rate (e.g. 44100
             * for a 22050 Hz AAC-LC core), halve timescale & duration so
             * QuickTime 6's Sound Media Handler matches 1024-sample AAC-LC. */
            size_t body_len = n - h;
            size_t body_out = *at;
            put_bytes(out, at, in + body_start, body_len);
            uint8_t ver = out[body_out];
            if (ver == 0 && body_len >= 20) {
                uint32_t ts = rd32(out + body_out + 12);
                uint32_t dur = rd32(out + body_out + 16);
                if (ts == heaac_sr[trak_idx] * 2u) {
                    wr32(out + body_out + 12, heaac_sr[trak_idx]);
                    wr32(out + body_out + 16, dur / 2u);
                    heaac_halved[trak_idx] = true;
                }
            } else if (ver == 1 && body_len >= 32) {
                uint32_t ts = rd32(out + body_out + 20);
                uint64_t dur = rd64(out + body_out + 24);
                if (ts == heaac_sr[trak_idx] * 2u) {
                    wr32(out + body_out + 20, heaac_sr[trak_idx]);
                    uint64_t hdur = dur / 2u;
                    wr32(out + body_out + 24, (uint32_t)(hdur >> 32));
                    wr32(out + body_out + 28, (uint32_t)(hdur & 0xFFFFFFFFu));
                    heaac_halved[trak_idx] = true;
                }
            }
        } else if (is_type(t, "stts") && out && trak_idx >= 0 && trak_idx < AU_MP4_MAX_TRAKS &&
                   heaac_halved[trak_idx] && n - h >= 8) {
            size_t body_len = n - h;
            size_t body_out = *at;
            put_bytes(out, at, in + body_start, body_len);
            uint32_t cnt = rd32(out + body_out + 4);
            size_t max_entries = (body_len - 8u) / 8u;
            if ((size_t)cnt > max_entries)
                cnt = (uint32_t)max_entries;
            for (uint32_t i = 0; i < cnt; i++) {
                size_t eoff = body_out + 8u + (size_t)i * 8u + 4u;
                uint32_t delta = rd32(out + eoff);
                if (delta >= 2u)
                    wr32(out + eoff, delta / 2u);
            }
        } else {
            /* Extract visual track dimensions from tkhd if available. */
            if (!out && info && is_type(t, "tkhd") && n - h >= 84) {
                uint8_t ver = in[body_start];
                size_t wh_off = (ver == 1) ? 88u : 76u;
                if (n - h >= wh_off + 8u) {
                    int w = (int)(rd32(in + body_start + wh_off) >> 16);
                    int ht = (int)(rd32(in + body_start + wh_off + 4) >> 16);
                    if (w > 0 && ht > 0 && w <= 4096 && ht <= 4096 && info->width == 0) {
                        info->width = w;
                        info->height = ht;
                    }
                }
            }
            put_bytes(out, at, in + body_start, n - h);
        }

        if (out) {
            size_t box_sz = *at - size_at;
            if (box_sz > 0xFFFFFFFFu)
                return false;
            wr32(out + size_at, (uint32_t)box_sz);
        }
    }
    return true;
}

static uint8_t *build_mov_common(const uint8_t *moov, size_t moov_len, const char *stream_url,
                                 uint64_t chunk_off_delta, size_t *out_len, AuMp4RefInfo *info)
{
    if (!moov || moov_len < 8 || !out_len)
        return NULL;
    size_t url_len = 0;
    if (stream_url) {
        if (!stream_url[0])
            return NULL;
        url_len = strlen(stream_url);
        if (url_len > 8192)
            return NULL;
    }

    size_t h = 0, n = 0;
    if (!box_at(moov, 0, moov_len, &h, &n) || !is_type(moov + 4, "moov"))
        return NULL;

    AuMp4RefInfo local_info;
    memset(&local_info, 0, sizeof local_info);
    uint32_t heaac_sr[AU_MP4_MAX_TRAKS];
    bool heaac_halved[AU_MP4_MAX_TRAKS];
    memset(heaac_sr, 0, sizeof heaac_sr);
    memset(heaac_halved, 0, sizeof heaac_halved);

    size_t len = 8;
    if (!rebuild_moov(moov, h, n, NULL, &len, stream_url, url_len, chunk_off_delta, &local_info, heaac_sr,
                      heaac_halved))
        return NULL;
    if (len < 8 || len > (size_t)AU_MP4_MAX_MOOV + 1024u * 1024u)
        return NULL;

    uint8_t *out = au_alloc(len);
    if (!out)
        return NULL;

    size_t at = 8;
    if (!rebuild_moov(moov, h, n, out, &at, stream_url, url_len, chunk_off_delta, NULL, heaac_sr, heaac_halved) ||
        at != len) {
        au_free(out);
        return NULL;
    }
    wr32(out, (uint32_t)at);
    memcpy(out + 4, "moov", 4);

    *out_len = len;
    if (info)
        *info = local_info;
    return out;
}

uint8_t *au_mp4_build_ref_mov(const uint8_t *moov, size_t moov_len, const char *stream_url, size_t *out_len,
                              AuMp4RefInfo *info)
{
    if (!stream_url || !stream_url[0])
        return NULL;
    return build_mov_common(moov, moov_len, stream_url, 0, out_len, info);
}

void au_mp4_write_self_mov_hdr(uint8_t hdr[AU_MP4_SELF_MOV_HDR_LEN], uint32_t mdat_payload_len)
{
    static const uint8_t kFtyp[20] = {
        0x00, 0x00, 0x00, 0x14, 'f', 't', 'y', 'p', 'q', 't', ' ', ' ', 0x20, 0x05, 0x03, 0x00, 'q', 't', ' ', ' '
    };
    memcpy(hdr, kFtyp, 20);
    wr32(hdr + 20, 8u + mdat_payload_len);
    memcpy(hdr + 24, "mdat", 4);
}

uint8_t *au_mp4_build_self_mov(const uint8_t *moov, size_t moov_len, uint64_t mdat_data_off, size_t *out_len,
                               AuMp4RefInfo *info)
{
    return build_mov_common(moov, moov_len, NULL, mdat_data_off, out_len, info);
}

static bool has_ci_suffix(const char *s, const char *sfx)
{
    if (!s || !sfx)
        return false;
    /* Strip query / fragment before checking extension. */
    size_t slen = 0;
    while (s[slen] && s[slen] != '?' && s[slen] != '#')
        slen++;
    size_t xlen = strlen(sfx);
    if (slen < xlen)
        return false;
    return au_ieq(s + slen - xlen, xlen, sfx, xlen);
}

bool au_mp4_is_video_type(const char *mime, const char *url)
{
    if (mime && mime[0]) {
        /* Match up to ';' parameter separator. */
        size_t mlen = 0;
        while (mime[mlen] && mime[mlen] != ';' && mime[mlen] != ' ')
            mlen++;
        if (au_ieq(mime, mlen, "video/mp4", 9) || au_ieq(mime, mlen, "video/x-m4v", 11) ||
            au_ieq(mime, mlen, "video/quicktime", 15) || au_ieq(mime, mlen, "audio/mp4", 9) ||
            au_ieq(mime, mlen, "audio/x-m4a", 11) || au_ieq(mime, mlen, "audio/webm", 10) ||
            au_ieq(mime, mlen, "video/webm", 10) || au_ieq(mime, mlen, "audio/mpeg", 10) ||
            au_ieq(mime, mlen, "audio/mp3", 9) || au_ieq(mime, mlen, "audio/x-mp3", 11) ||
            au_ieq(mime, mlen, "audio/mpeg3", 11) || au_ieq(mime, mlen, "audio/x-mpeg-3", 14) ||
            au_ieq(mime, mlen, "audio/wav", 9) || au_ieq(mime, mlen, "audio/x-wav", 11) ||
            au_ieq(mime, mlen, "audio/wave", 10) || au_ieq(mime, mlen, "audio/aiff", 10) ||
            au_ieq(mime, mlen, "audio/x-aiff", 12) || au_ieq(mime, mlen, "application/vnd.apple.mpegurl", 29) ||
            au_ieq(mime, mlen, "application/x-mpegurl", 21) || au_ieq(mime, mlen, "audio/mpegurl", 13) ||
            au_ieq(mime, mlen, "audio/x-mpegurl", 15))
            return true;
    }
    if (url && (has_ci_suffix(url, ".mp4") || has_ci_suffix(url, ".m4v") || has_ci_suffix(url, ".mov") ||
                has_ci_suffix(url, ".m4a") || has_ci_suffix(url, ".webm") || has_ci_suffix(url, ".m3u8") ||
                has_ci_suffix(url, ".mp3") || has_ci_suffix(url, ".wav") || has_ci_suffix(url, ".aif") ||
                has_ci_suffix(url, ".aiff")))
        return true;
    return false;
}
