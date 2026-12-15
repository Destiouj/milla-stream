/* Recordilla native Mac OS 9 A/V player engine (Zero QuickTime 6, Zero Loopback). */
#include "rec_player.h"

#include "core/core.h"
#include "media/aud_dec.h"
#include "media/aud_mac.h"
#include "media/mp4_demux.h"
#include "media/stream_buf.h"
#include "media/vid_blit.h"
#include "media/vid_dec.h"
#include "media/webm_demux.h"

#include <stdio.h>
#include <string.h>

enum {
    kPlainDBoxProc = 2,
    kCtrlBarH = 28,
    kVidWinCap = 2048u * 1024u, /* 2 MB RAM window for video / muxed */
    kAudWinCap = 512u * 1024u,  /* 512 KB RAM window for audio */
    kDashProbeBytes = 32u * 1024u,
    kProgProbeBytes = 128u * 1024u,
    kMaxMoovBytes = 6u * 1024u * 1024u
};

typedef enum {
    PS_IDLE = 0,
    PS_PROBE_MOOV,    /* Progressive MP4/M4A: locating & parsing moov */
    PS_PROBE_DASH,    /* DASH 1-track or 2-track: parsing init moov + sidx */
    PS_PLAYING,       /* Active A/V streaming & playback */
    PS_ERROR
} PlayerState;

struct RecPlayer {
    WindowPtr win;
    WindowPtr fs_win;
    AuNet *net;
    Rect rect;
    Rect clip_rect;
    bool has_clip;
    bool counted;
    PlayerState state;

    bool want_video;
    bool want_fullscreen;
    bool two_track;
    bool aud_is_webm;
    bool paused;
    bool finished;
    bool finished_reported;
    int32_t seek_aud_target_ms;
    bool seek_wait_video;
    unsigned long seek_wait_tick;
    uint16_t volume;

    /* Streams & demuxers */
    StreamBuf *v_sb; /* video or muxed stream */
    StreamBuf *a_sb; /* separate audio stream when two_track (or audio-only) */
    Mp4Demux v_demux;
    Mp4Demux a_demux;
    WebmDemux w_demux;

    /* Probe state for progressive MP4 */
    uint64_t probe_off;
    uint64_t moov_off;
    uint64_t moov_size;
    uint8_t *moov_buf;
    size_t moov_got;
    int probe_hops;

    /* Playback cursors */
    uint32_t v_idx;
    uint32_t a_idx;
    int v_seg; /* DASH sidx index */
    int a_seg;
    bool v_moof_ready;
    bool a_moof_ready;
    bool v_eof;
    bool a_eof;

    /* Decoders & Mac OS 9 Sound Manager output */
    VidDec *vdec;
    AudDec *adec;
    AudMac *amac;
    int16_t pcm_tmp[4096 * 2];

    /* Video-only fallback clock (when no audio track is present) */
    uint32_t vclock_base_ms;
    unsigned long vclock_start_tick;
    unsigned long last_paint_tick;
    unsigned long last_bar_tick;

    /* Offscreen GWorld matching screen bit depth (16-bit or 32-bit) */
    GWorldPtr gw;
    int gw_w;
    int gw_h;
    int gw_depth;
    Rect vid_dst_rect;
    bool have_frame;

    /* Transport bar hit rects (window-local to active window) */
    Rect r_bar;
    Rect r_btn_play;
    Rect r_scrub;
    Rect r_btn_fs;
    Rect r_btn_vol_dn;
    Rect r_btn_vol_up;

    char label[48];
    char status_msg[160];
};

static void to_pstr(const char *s, Str255 out)
{
    if (!s) {
        out[0] = 0;
        return;
    }
    size_t n = strlen(s);
    if (n > 255)
        n = 255;
    out[0] = (unsigned char)n;
    if (n > 0)
        memcpy(out + 1, s, n);
}

static int g_rec_active_players = 0;

static void rec_set_counted(RecPlayer *p, bool on)
{
    if (!p || p->counted == on)
        return;
    p->counted = on;
    g_rec_active_players += on ? 1 : -1;
    if (g_rec_active_players < 0)
        g_rec_active_players = 0;
}

static bool rec_is_clipped_out(const RecPlayer *p)
{
    if (!p || p->fs_win || !p->has_clip)
        return false;
    return p->clip_rect.right <= p->clip_rect.left || p->clip_rect.bottom <= p->clip_rect.top;
}

static WindowPtr active_win(const RecPlayer *p) { return p->fs_win ? p->fs_win : p->win; }

static void inval_active(RecPlayer *p, const Rect *r)
{
    WindowPtr w = active_win(p);
    if (!w || !r)
        return;
    Rect ir = *r;
    if (!p->fs_win && p->has_clip) {
        if (!SectRect(&ir, &p->clip_rect, &ir))
            return;
    }
    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)w);
    InvalRect(&ir);
    SetPort(saved);
}

static void set_status(RecPlayer *p, const char *msg)
{
    snprintf(p->status_msg, sizeof p->status_msg, "%s", msg ? msg : "");
    inval_active(p, p->fs_win ? &p->r_bar : &p->rect);
}

static void set_error(RecPlayer *p, const char *msg)
{
    p->state = PS_ERROR;
    rec_set_counted(p, false);
    set_status(p, msg ? msg : "Playback error.");
}

static void free_gworld(RecPlayer *p)
{
    if (p->gw) {
        DisposeGWorld(p->gw);
        p->gw = NULL;
    }
    p->gw_w = 0;
    p->gw_h = 0;
    p->gw_depth = 0;
    p->have_frame = false;
}

static void compute_layout(RecPlayer *p)
{
    WindowPtr aw = active_win(p);
    if (!aw)
        return;
    Rect box;
    if (p->fs_win)
        GetWindowPortBounds(p->fs_win, &box);
    else
        box = p->rect;

    short vid_bottom = box.bottom;
    if (p->fs_win) {
        /* Fullscreen: hide all UI chrome for pure video & maximum PPC performance */
        SetRect(&p->r_bar, 0, 0, 0, 0);
        SetRect(&p->r_btn_play, 0, 0, 0, 0);
        SetRect(&p->r_btn_fs, 0, 0, 0, 0);
        SetRect(&p->r_btn_vol_up, 0, 0, 0, 0);
        SetRect(&p->r_btn_vol_dn, 0, 0, 0, 0);
        SetRect(&p->r_scrub, 0, 0, 0, 0);
    } else {
        /* Transport bar along bottom (or full box in compact <=44px audio bar mode) */
        bool compact = (box.bottom - box.top) <= 44;
        p->r_bar.left = (short)(box.left + 1);
        p->r_bar.right = (short)(box.right - 1);
        p->r_bar.bottom = (short)(box.bottom - 1);
        p->r_bar.top = compact ? (short)(box.top + 1) : (short)(p->r_bar.bottom - kCtrlBarH);
        vid_bottom = compact ? box.top : p->r_bar.top;

        short bar_h = (short)(p->r_bar.bottom - p->r_bar.top);
        short pad_y = bar_h >= 24 ? 4 : 2;
        short by0 = (short)(p->r_bar.top + pad_y);
        short by1 = (short)(p->r_bar.bottom - pad_y);

        p->r_btn_play.left = (short)(p->r_bar.left + 6);
        p->r_btn_play.right = (short)(p->r_btn_play.left + 44);
        p->r_btn_play.top = by0;
        p->r_btn_play.bottom = by1;

        if (compact) {
            SetRect(&p->r_btn_fs, 0, 0, 0, 0);
            p->r_btn_vol_up.right = (short)(p->r_bar.right - 6);
        } else {
            p->r_btn_fs.right = (short)(p->r_bar.right - 6);
            p->r_btn_fs.left = (short)(p->r_btn_fs.right - 28);
            p->r_btn_fs.top = by0;
            p->r_btn_fs.bottom = by1;
            p->r_btn_vol_up.right = (short)(p->r_btn_fs.left - 4);
        }
        p->r_btn_vol_up.left = (short)(p->r_btn_vol_up.right - 20);
        p->r_btn_vol_up.top = by0;
        p->r_btn_vol_up.bottom = by1;

        p->r_btn_vol_dn.right = (short)(p->r_btn_vol_up.left - 2);
        p->r_btn_vol_dn.left = (short)(p->r_btn_vol_dn.right - 20);
        p->r_btn_vol_dn.top = by0;
        p->r_btn_vol_dn.bottom = by1;

        /* Leave 42px on left for MM:SS and 44px on right for MM:SS */
        p->r_scrub.left = (short)(p->r_btn_play.right + 46);
        p->r_scrub.right = (short)(p->r_btn_vol_dn.left - 48);
        short sc_pad = bar_h >= 26 ? 8 : 6;
        p->r_scrub.top = (short)(p->r_bar.top + sc_pad);
        p->r_scrub.bottom = (short)(p->r_bar.bottom - sc_pad);
        if (p->r_scrub.right < p->r_scrub.left + 20)
            p->r_scrub.right = (short)(p->r_scrub.left + 20);
    }

    /* Video destination rect inside [box.top .. vid_bottom] */
    long vw = (p->v_demux.video.present && p->v_demux.video.width > 0) ? p->v_demux.video.width : 16;
    long vh = (p->v_demux.video.present && p->v_demux.video.height > 0) ? p->v_demux.video.height : 9;
    short pad = p->fs_win ? 0 : 4;
    short avail_w = (short)((box.right - box.left) - pad);
    short avail_h = (short)((vid_bottom - box.top) - pad);
    if (avail_w < 32)
        avail_w = 32;
    if (avail_h < 24)
        avail_h = 24;

    long fw, fh;
    /* Prefer exact 1:1 native pixel blitting whenever the video fits! */
    if (vw <= avail_w && vh <= avail_h) {
        fw = vw;
        fh = vh;
    } else {
        fw = avail_w;
        fh = (fw * vh) / vw;
        if (fh > avail_h) {
            fh = avail_h;
            fw = (fh * vw) / vh;
        }
    }
    fw &= ~1L;
    fh &= ~1L;
    if (fw < 32)
        fw = 32;
    if (fh < 24)
        fh = 24;

    short cx = (short)((box.left + box.right - fw) / 2);
    short cy = (short)((box.top + vid_bottom - fh) / 2);
    p->vid_dst_rect.left = cx;
    p->vid_dst_rect.top = cy;
    p->vid_dst_rect.right = (short)(cx + fw);
    p->vid_dst_rect.bottom = (short)(cy + fh);
}

static bool ensure_gworld(RecPlayer *p, int w, int h)
{
    WindowPtr aw = active_win(p);
    if (!aw || w <= 0 || h <= 0)
        return false;

    /* Match the screen's pixel depth (16-bit RGB555 or 32-bit xRGB8888) for zero-conversion CopyBits! */
    CGrafPtr cport = (CGrafPtr)aw;
    int depth = 32;
    if ((cport->portVersion & 0xC000) == 0xC000 && cport->portPixMap) {
        short ps = (**cport->portPixMap).pixelSize;
        if (ps <= 16)
            depth = 16;
    }

    if (p->gw && p->gw_w == w && p->gw_h == h && p->gw_depth == depth)
        return true;

    free_gworld(p);
    Rect r;
    SetRect(&r, 0, 0, (short)w, (short)h);
    QDErr err = NewGWorld(&p->gw, (short)depth, &r, NULL, NULL, useTempMem);
    if (err != noErr || !p->gw)
        err = NewGWorld(&p->gw, (short)depth, &r, NULL, NULL, 0);
    if (err != noErr || !p->gw) {
        p->gw = NULL;
        return false;
    }
    PixMapHandle pm = GetGWorldPixMap(p->gw);
    if (!LockPixels(pm)) {
        free_gworld(p);
        return false;
    }
    p->gw_w = w;
    p->gw_h = h;
    p->gw_depth = depth;
    return true;
}

static void blit_gworld_to_window(RecPlayer *p)
{
    WindowPtr aw = active_win(p);
    if (!aw || !p->gw || !p->have_frame || rec_is_clipped_out(p))
        return;
    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)aw);
    RgnHandle old_clip = NULL;
    if (!p->fs_win && p->has_clip) {
        old_clip = NewRgn();
        if (old_clip) {
            GetClip(old_clip);
            RgnHandle cr = NewRgn();
            if (cr) {
                RectRgn(cr, &p->clip_rect);
                SectRgn(old_clip, cr, cr);
                SetClip(cr);
                DisposeRgn(cr);
            }
        }
    }
    ForeColor(blackColor);
    BackColor(whiteColor);
    Rect src;
    SetRect(&src, 0, 0, (short)p->gw_w, (short)p->gw_h);
    CopyBits(&((GrafPtr)p->gw)->portBits, &((GrafPtr)aw)->portBits, &src, &p->vid_dst_rect, srcCopy, NULL);
    if (old_clip) {
        SetClip(old_clip);
        DisposeRgn(old_clip);
    }
    SetPort(saved);
}

static void fmt_mmss(uint32_t ms, char out[16])
{
    unsigned long sec = (unsigned long)(ms / 1000u);
    unsigned long m = sec / 60u;
    unsigned long s = sec % 60u;
    if (m >= 60u) {
        unsigned long h = m / 60u;
        m %= 60u;
        snprintf(out, 16, "%lu:%02lu:%02lu", h, m, s);
    } else {
        snprintf(out, 16, "%lu:%02lu", m, s);
    }
}

static void draw_ctrl_bar(RecPlayer *p)
{
    if (!p || p->fs_win || rec_is_clipped_out(p))
        return;
    WindowPtr aw = active_win(p);
    if (!aw)
        return;
    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)aw);
    RgnHandle old_clip = NULL;
    if (p->has_clip) {
        old_clip = NewRgn();
        if (old_clip) {
            GetClip(old_clip);
            RgnHandle cr = NewRgn();
            if (cr) {
                RectRgn(cr, &p->clip_rect);
                SectRgn(old_clip, cr, cr);
                SetClip(cr);
                DisposeRgn(cr);
            }
        }
    }

    RGBColor bar_bg = {0xD8D8, 0xD8D8, 0xD8D8};
    RGBColor bar_hi = {0xF4F4, 0xF4F4, 0xF4F4};
    RGBColor bar_ln = {0x6666, 0x6666, 0x6666};
    RGBColor btn_bg = {0xEEEE, 0xEEEE, 0xEEEE};
    RGBColor txt_c = {0x1111, 0x1111, 0x1111};
    RGBColor trk_bg = {0x3030, 0x3434, 0x3A3A};
    RGBColor buf_c = {0x6060, 0x8080, 0xA8A8};
    RGBColor fill_c = {0x2B2B, 0x7373, 0xD4D4};
    RGBColor thumb_c = {0xF8F8, 0xF8F8, 0xF8F8};

    RGBBackColor(&bar_bg);
    EraseRect(&p->r_bar);
    RGBForeColor(&bar_hi);
    MoveTo(p->r_bar.left, p->r_bar.top);
    LineTo(p->r_bar.right, p->r_bar.top);
    RGBForeColor(&bar_ln);
    MoveTo(p->r_bar.left, (short)(p->r_bar.top + 1));
    LineTo(p->r_bar.right, (short)(p->r_bar.top + 1));

    TextFont(3);
    TextSize(9);
    TextFace(0);

    /* Helper macro-like inline button draws */
    Rect btns[4] = {p->r_btn_play, p->r_btn_vol_dn, p->r_btn_vol_up, p->r_btn_fs};
    const char *lbls[4] = {(p->state == PS_PLAYING && !p->paused) ? "Pause" : "Play", "-", "+",
                           p->fs_win ? "Win" : "FS"};
    for (int i = 0; i < 4; i++) {
        if (btns[i].right <= btns[i].left || btns[i].bottom <= btns[i].top)
            continue;
        RGBForeColor(&btn_bg);
        PaintRect(&btns[i]);
        RGBForeColor(&bar_ln);
        FrameRect(&btns[i]);
        RGBForeColor(&txt_c);
        Str255 ps;
        to_pstr(lbls[i], ps);
        short tw = StringWidth(ps);
        short cx = (short)((btns[i].left + btns[i].right - tw) / 2);
        short cy = (short)(btns[i].bottom - 6);
        MoveTo(cx, cy);
        DrawString(ps);
    }

    /* Position & duration labels */
    uint32_t pos_ms = rec_player_position_ms(p);
    uint32_t dur_ms = rec_player_duration_ms(p);
    if (dur_ms > 0 && pos_ms > dur_ms)
        pos_ms = dur_ms;

    char t_pos[16], t_dur[16];
    fmt_mmss(pos_ms, t_pos);
    fmt_mmss(dur_ms, t_dur);
    Str255 ppos, pdur;
    to_pstr(t_pos, ppos);
    to_pstr(t_dur, pdur);

    RGBForeColor(&txt_c);
    MoveTo((short)(p->r_btn_play.right + 6), (short)(p->r_bar.bottom - 10));
    DrawString(ppos);
    MoveTo((short)(p->r_scrub.right + 6), (short)(p->r_bar.bottom - 10));
    DrawString(pdur);

    /* Scrub bar background */
    RGBForeColor(&trk_bg);
    PaintRect(&p->r_scrub);
    RGBForeColor(&bar_ln);
    FrameRect(&p->r_scrub);

    short inner_w = (short)(p->r_scrub.right - p->r_scrub.left - 2);
    if (inner_w > 4 && dur_ms > 0) {
        /* Buffered ahead indicator */
        StreamBuf *ref_sb = p->v_sb ? p->v_sb : p->a_sb;
        if (ref_sb && stream_buf_total_len(ref_sb) > 0) {
            uint64_t tot = stream_buf_total_len(ref_sb);
            uint64_t cur_byte = 0;
            if (p->v_demux.video.present && p->v_idx < p->v_demux.video.sample_count)
                cur_byte = p->v_demux.video.samples[p->v_idx].offset;
            else if (p->aud_is_webm && p->w_demux.ok)
                cur_byte = p->w_demux.cur_off;
            else if (p->a_demux.audio.present && p->a_idx < p->a_demux.audio.sample_count)
                cur_byte = p->a_demux.audio.samples[p->a_idx].offset;
            else if (p->v_demux.audio.present && p->a_idx < p->v_demux.audio.sample_count)
                cur_byte = p->v_demux.audio.samples[p->a_idx].offset;
            size_t ahead = stream_buf_buffered_ahead(ref_sb, cur_byte);
            uint64_t buf_end = cur_byte + ahead;
            if (buf_end > tot)
                buf_end = tot;
            short bx = (short)((buf_end * (uint64_t)inner_w) / tot);
            if (bx > 0) {
                Rect br = {(short)(p->r_scrub.top + 1), (short)(p->r_scrub.left + 1), (short)(p->r_scrub.bottom - 1),
                           (short)(p->r_scrub.left + 1 + bx)};
                RGBForeColor(&buf_c);
                PaintRect(&br);
            }
        }

        /* Played progress fill + thumb */
        short px = (short)(((uint64_t)pos_ms * (uint64_t)inner_w) / (uint64_t)dur_ms);
        if (px > inner_w)
            px = inner_w;
        if (px > 0) {
            Rect fr = {(short)(p->r_scrub.top + 1), (short)(p->r_scrub.left + 1), (short)(p->r_scrub.bottom - 1),
                       (short)(p->r_scrub.left + 1 + px)};
            RGBForeColor(&fill_c);
            PaintRect(&fr);
        }
        Rect th = {(short)(p->r_scrub.top - 1), (short)(p->r_scrub.left + px - 2), (short)(p->r_scrub.bottom + 1),
                   (short)(p->r_scrub.left + px + 4)};
        if (th.left < p->r_scrub.left)
            th.left = p->r_scrub.left;
        if (th.right > p->r_scrub.right)
            th.right = p->r_scrub.right;
        RGBForeColor(&thumb_c);
        PaintRect(&th);
        RGBForeColor(&bar_ln);
        FrameRect(&th);
    }

    ForeColor(blackColor);
    BackColor(whiteColor);
    if (old_clip) {
        SetClip(old_clip);
        DisposeRgn(old_clip);
    }
    SetPort(saved);
}

static void draw_canvas(RecPlayer *p, WindowPtr target, const Rect *box)
{
    if (!p || !target || !box)
        return;
    if (target != p->fs_win && rec_is_clipped_out(p))
        return;
    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)target);
    RgnHandle old_clip = NULL;
    if (target != p->fs_win && p->has_clip) {
        old_clip = NewRgn();
        if (old_clip) {
            GetClip(old_clip);
            RgnHandle cr = NewRgn();
            if (cr) {
                RectRgn(cr, &p->clip_rect);
                SectRgn(old_clip, cr, cr);
                SetClip(cr);
                DisposeRgn(cr);
            }
        }
    }

    RGBColor bg = (target == p->fs_win) ? (RGBColor){0, 0, 0} : (RGBColor){0x1010, 0x1010, 0x1414};
    RGBColor br = {0x5555, 0x5555, 0x5A5A};
    RGBColor fg = {0xF0F0, 0xF0F0, 0xF0F0};
    RGBColor dim = {0x8888, 0x8888, 0x9090};

    Rect vid_area = *box;
    bool compact = (!p->fs_win && (box->bottom - box->top) <= 44);
    if (!p->fs_win)
        vid_area.bottom = p->r_bar.top;
    if (!compact || p->state == PS_ERROR) {
        RGBBackColor(&bg);
        EraseRect(compact ? box : &vid_area);
    }
    if (!p->fs_win) {
        RGBForeColor(&br);
        FrameRect(box);
    }

    if (compact && p->state == PS_ERROR) {
        RGBForeColor(&fg);
        TextFont(3);
        TextSize(9);
        TextFace(0);
        Str255 ps;
        to_pstr(p->status_msg[0] ? p->status_msg : "Playback error.", ps);
        MoveTo((short)(box->left + 8), (short)((box->top + box->bottom) / 2 + 4));
        DrawString(ps);
    } else if (compact) {
        /* Compact audio bar: draw_ctrl_bar fills box cleanly */
    } else if (p->fs_win && target == p->win) {
        RGBForeColor(&fg);
        TextFont(3);
        TextSize(10);
        TextFace(0);
        Str255 ps;
        to_pstr("Fullscreen active - Esc or Cmd+F to return.", ps);
        short tw = StringWidth(ps);
        MoveTo((short)((box->left + box->right - tw) / 2), (short)((box->top + box->bottom) / 2));
        DrawString(ps);
    } else if (p->state == PS_PLAYING && p->vdec && p->have_frame) {
        blit_gworld_to_window(p);
    } else {
        RGBForeColor(&fg);
        TextFont(3);
        TextSize(10);
        TextFace(0);
        const char *msg = p->status_msg[0] ? p->status_msg : "Ready. File > Open File (Cmd+O) or Open URL (Cmd+U).";
        Str255 ps;
        to_pstr(msg, ps);
        short tw = StringWidth(ps);
        short cx = (short)((vid_area.left + vid_area.right - tw) / 2);
        short cy = (short)((vid_area.top + vid_area.bottom) / 2);
        if (cx < vid_area.left + 10)
            cx = (short)(vid_area.left + 10);
        MoveTo(cx, cy);
        DrawString(ps);

        if (p->state == PS_PLAYING && !p->vdec) {
            RGBForeColor(&dim);
            TextSize(9);
            Str255 sub;
            to_pstr(p->aud_is_webm ? "Native Opus Audio (libopus + Sound Manager, Zero QuickTime)"
                                   : "Native AAC Audio (FAAD2 + Sound Manager, Zero QuickTime)",
                    sub);
            short sw = StringWidth(sub);
            MoveTo((short)((vid_area.left + vid_area.right - sw) / 2), (short)(cy + 18));
            DrawString(sub);
        }
    }

    if (target == active_win(p) && !p->fs_win && !(compact && p->state == PS_ERROR))
        draw_ctrl_bar(p);

    ForeColor(blackColor);
    BackColor(whiteColor);
    if (old_clip) {
        SetClip(old_clip);
        DisposeRgn(old_clip);
    }
    SetPort(saved);
}

/* ---- Decoder setup after demux succeeds ---- */

static bool start_decoders(RecPlayer *p)
{
    Mp4Track *vt = (p->want_video && p->v_demux.video.present) ? &p->v_demux.video : NULL;
    Mp4Track *at = p->a_demux.audio.present ? &p->a_demux.audio : (p->v_demux.audio.present ? &p->v_demux.audio : NULL);
    bool have_aud = p->aud_is_webm ? p->w_demux.ok : (at != NULL);

    if (!vt && !have_aud) {
        set_error(p, "No playable H.264, AAC, or Opus tracks.");
        return false;
    }

    if (p->aud_is_webm && p->w_demux.ok) {
        p->adec = aud_dec_open_opus(p->w_demux.channels, p->w_demux.sample_rate);
        if (!p->adec) {
            set_error(p, "Could not initialize Opus audio decoder.");
            return false;
        }
        uint32_t rate = aud_dec_sample_rate(p->adec);
        p->amac = aud_mac_open(rate ? rate : 48000u);
        if (!p->amac) {
            set_error(p, "Could not open Mac OS 9 Sound Manager channel.");
            return false;
        }
        aud_mac_set_volume(p->amac, p->volume);
    } else if (at) {
        p->adec = aud_dec_open(at->asc, at->asc_len);
        if (!p->adec) {
            set_error(p, "Could not initialize AAC audio decoder.");
            return false;
        }
        uint32_t rate = aud_dec_sample_rate(p->adec);
        if (rate == 0)
            rate = at->sample_rate ? at->sample_rate : 44100u;
        p->amac = aud_mac_open(rate);
        if (!p->amac) {
            set_error(p, "Could not open Mac OS 9 Sound Manager channel.");
            return false;
        }
        aud_mac_set_volume(p->amac, p->volume);
    }

    if (vt) {
        p->vdec = vid_dec_open(vt->avcC, vt->avcC_len);
        if (!p->vdec) {
            if (!have_aud) {
                set_error(p, "Could not initialize H.264 decoder.");
                return false;
            }
            /* If H.264 fails (e.g. Main/High without AVCDecLib), keep playing audio cleanly */
            snprintf(p->status_msg, sizeof p->status_msg, "Install AVCDecLib for High/Main H.264 (playing audio)");
        }
    }

    p->state = PS_PLAYING;
    p->paused = false;
    p->finished = false;
    p->finished_reported = false;
    p->seek_aud_target_ms = -1;
    p->seek_wait_video = false;
    p->v_idx = 0;
    p->a_idx = 0;
    p->v_seg = 0;
    p->a_seg = 0;
    p->v_moof_ready = false;
    p->a_moof_ready = false;
    p->v_eof = (p->vdec == NULL);
    p->a_eof = (p->adec == NULL);
    p->vclock_base_ms = 0;
    p->vclock_start_tick = TickCount();
    p->last_paint_tick = p->vclock_start_tick;
    p->last_bar_tick = p->vclock_start_tick;

    /* Seek streams to first media byte offset (skipping past moov/sidx/ebml) */
    if (p->aud_is_webm) {
        StreamBuf *asb = p->a_sb ? p->a_sb : p->v_sb;
        if (asb && p->w_demux.first_cluster_off > 0)
            stream_buf_seek(asb, p->w_demux.first_cluster_off);
    }
    if (p->v_demux.ok && !p->v_demux.fragmented && p->v_sb) {
        uint64_t off = UINT64_MAX;
        if (p->vdec && vt && vt->sample_count > 0 && vt->samples[0].offset < off)
            off = vt->samples[0].offset;
        if (p->adec && !p->aud_is_webm && p->v_demux.audio.present && p->v_demux.audio.sample_count > 0 &&
            p->v_demux.audio.samples[0].offset < off)
            off = p->v_demux.audio.samples[0].offset;
        if (off != UINT64_MAX)
            stream_buf_seek(p->v_sb, off);
    } else if (p->v_demux.ok || p->a_demux.ok) {
        if (p->v_sb && p->v_demux.sidx_count > 0)
            stream_buf_seek(p->v_sb, p->v_demux.sidx_segs[0].offset);
        if (p->a_sb && !p->aud_is_webm && p->a_demux.sidx_count > 0)
            stream_buf_seek(p->a_sb, p->a_demux.sidx_segs[0].offset);
    }

    if (p->vdec && p->want_fullscreen)
        rec_player_set_fullscreen(p, true);
    compute_layout(p);

    char msg[128];
    if (p->vdec)
        snprintf(msg, sizeof msg, "Playing %s [%s]", p->label[0] ? p->label : "MP4", vid_dec_backend_name(p->vdec));
    else
        snprintf(msg, sizeof msg, "Playing %s", p->label[0] ? p->label : (p->aud_is_webm ? "Opus Audio" : "AAC Audio"));
    set_status(p, msg);
    return true;
}

/* ---- Probing ---- */

static void step_probe_moov(RecPlayer *p)
{
    if (!p->v_sb)
        return;
    if (stream_buf_has_error(p->v_sb)) {
        set_error(p, stream_buf_error(p->v_sb));
        return;
    }

    /* Phase B: downloading the moov box itself once located */
    if (p->moov_size > 0) {
        if (p->moov_size > kMaxMoovBytes) {
            set_error(p, "MP4 index too large for RAM.");
            return;
        }
        if (!p->moov_buf) {
            p->moov_buf = au_alloc((size_t)p->moov_size);
            p->moov_got = 0;
        }
        while (p->moov_got < (size_t)p->moov_size) {
            size_t rem = (size_t)p->moov_size - p->moov_got;
            size_t ask = rem > 65536u ? 65536u : rem;
            const uint8_t *ptr = NULL;
            if (!stream_buf_peek(p->v_sb, p->moov_off + p->moov_got, ask, &ptr)) {
                if (stream_buf_eof(p->v_sb, p->moov_off + p->moov_got)) {
                    set_error(p, "Truncated MP4 index.");
                }
                return;
            }
            memcpy(p->moov_buf + p->moov_got, ptr, ask);
            p->moov_got += ask;
            stream_buf_consume_to(p->v_sb, p->moov_off + p->moov_got);
        }
        bool ok = mp4_demux_parse_moov(&p->v_demux, p->moov_buf, (size_t)p->moov_size);
        au_free(p->moov_buf);
        p->moov_buf = NULL;
        p->moov_size = 0;
        if (!ok) {
            set_error(p, p->v_demux.error[0] ? p->v_demux.error : "Could not parse MP4 moov.");
            return;
        }
        if (p->v_demux.fragmented) {
            /* Single-file fragmented MP4 (e.g. direct DASH URL): switch to DASH init probe */
            p->a_sb = p->v_sb;
            p->v_sb = NULL;
            mp4_demux_free(&p->v_demux);
            mp4_demux_init(&p->v_demux);
            p->state = PS_PROBE_DASH;
            stream_buf_seek(p->a_sb, 0);
            return;
        }
        start_decoders(p);
        return;
    }

    /* Phase A: walk top-level boxes to locate moov */
    size_t avail = stream_buf_buffered_ahead(p->v_sb, p->probe_off);
    if (avail < 16) {
        const uint8_t *ptr = NULL;
        (void)stream_buf_peek(p->v_sb, p->probe_off, 16, &ptr);
        if (stream_buf_eof(p->v_sb, p->probe_off))
            set_error(p, "MP4 moov box not found.");
        return;
    }
    size_t inspect = avail > kProgProbeBytes ? kProgProbeBytes : avail;
    const uint8_t *ptr = NULL;
    if (!stream_buf_peek(p->v_sb, p->probe_off, inspect, &ptr))
        return;

    if (p->probe_off == 0 && webm_is_ebml(ptr, inspect)) {
        if (inspect < kDashProbeBytes && !stream_buf_eof(p->v_sb, inspect)) {
            const uint8_t *wptr = NULL;
            if (!stream_buf_peek(p->v_sb, 0, kDashProbeBytes, &wptr))
                return;
            ptr = wptr;
            inspect = kDashProbeBytes;
        }
        if (!webm_demux_parse_header(&p->w_demux, ptr, inspect)) {
            set_error(p, "Could not parse WebM Opus header.");
            return;
        }
        p->aud_is_webm = true;
        start_decoders(p);
        return;
    }

    uint64_t moff = 0, msz = 0, next = 0;
    int rc = mp4_probe_find_moov(ptr, inspect, p->probe_off, &moff, &msz, &next);
    if (rc == 1) {
        if (msz == 0 && stream_buf_total_len(p->v_sb) > moff)
            msz = stream_buf_total_len(p->v_sb) - moff;
        if (msz < 16) {
            set_error(p, "Invalid MP4 moov size.");
            return;
        }
        p->moov_off = moff;
        p->moov_size = msz;
        p->moov_got = 0;
        stream_buf_seek(p->v_sb, moff);
    } else if (rc == 2) {
        p->probe_hops++;
        if (p->probe_hops > 64) {
            set_error(p, "Too many MP4 boxes before moov.");
            return;
        }
        p->probe_off = next;
        stream_buf_seek(p->v_sb, next);
    } else if (rc < 0) {
        set_error(p, "Not a valid MP4/M4A file.");
    }
}

static void step_probe_dash(RecPlayer *p)
{
    if (p->a_sb && stream_buf_has_error(p->a_sb)) {
        set_error(p, stream_buf_error(p->a_sb));
        return;
    }
    if (p->v_sb && stream_buf_has_error(p->v_sb)) {
        set_error(p, stream_buf_error(p->v_sb));
        return;
    }

    if (p->a_sb && !p->a_demux.ok && !p->w_demux.ok) {
        size_t need = kDashProbeBytes;
        uint64_t tot = stream_buf_total_len(p->a_sb);
        if (tot > 0 && tot < need)
            need = (size_t)tot;
        const uint8_t *ptr = NULL;
        if (!stream_buf_peek(p->a_sb, 0, need, &ptr))
            return;
        if (webm_is_ebml(ptr, need)) {
            if (!webm_demux_parse_header(&p->w_demux, ptr, need)) {
                set_error(p, "Could not parse WebM Opus header.");
                return;
            }
            p->aud_is_webm = true;
        } else if (!mp4_demux_parse_dash_init(&p->a_demux, ptr, need)) {
            set_error(p, "Could not parse DASH audio index.");
            return;
        }
    }

    if (p->v_sb && !p->v_demux.ok) {
        size_t need = kDashProbeBytes;
        uint64_t tot = stream_buf_total_len(p->v_sb);
        if (tot > 0 && tot < need)
            need = (size_t)tot;
        const uint8_t *ptr = NULL;
        if (!stream_buf_peek(p->v_sb, 0, need, &ptr))
            return;
        if (!mp4_demux_parse_dash_init(&p->v_demux, ptr, need)) {
            set_error(p, "Could not parse DASH video index.");
            return;
        }
    }

    if ((!p->a_sb || p->a_demux.ok || p->w_demux.ok) && (!p->v_sb || p->v_demux.ok))
        start_decoders(p);
}

/* ---- DASH fragment helper ---- */

static bool ensure_dash_moof(StreamBuf *sb, Mp4Demux *d, bool for_video, int *seg_idx, uint32_t *sample_idx,
                             bool *moof_ready, bool *track_eof)
{
    if (!d->fragmented)
        return true;
    if (*moof_ready) {
        Mp4Track *tr = for_video ? &d->video : &d->audio;
        if (*sample_idx < tr->sample_count)
            return true;
        /* Advance to next sidx segment */
        (*seg_idx)++;
        *sample_idx = 0;
        *moof_ready = false;
    }
    if (*seg_idx < 0 || (uint32_t)*seg_idx >= d->sidx_count) {
        *track_eof = true;
        return false;
    }
    const DashSegEntry *sg = &d->sidx_segs[*seg_idx];
    /* Peek the moof header (first 8 bytes tell us exact moof length) */
    const uint8_t *hdr = NULL;
    if (!stream_buf_peek(sb, sg->offset, 8, &hdr))
        return false;
    uint32_t moof_sz =
        ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) | ((uint32_t)hdr[2] << 8) | (uint32_t)hdr[3];
    if (moof_sz < 16 || moof_sz > 256u * 1024u) {
        *track_eof = true;
        return false;
    }
    const uint8_t *moof = NULL;
    if (!stream_buf_peek(sb, sg->offset, moof_sz, &moof))
        return false;
    if (!mp4_demux_parse_moof(d, for_video, moof, moof_sz, sg->offset, sg->start_ms)) {
        *track_eof = true;
        return false;
    }
    *sample_idx = 0;
    *moof_ready = true;
    return true;
}

/* ---- Active Playback Pump ---- */

static void step_playing(RecPlayer *p)
{
    if (p->v_sb && stream_buf_has_error(p->v_sb)) {
        set_error(p, stream_buf_error(p->v_sb));
        return;
    }
    if (p->a_sb && stream_buf_has_error(p->a_sb)) {
        set_error(p, stream_buf_error(p->a_sb));
        return;
    }

    if (p->amac)
        aud_mac_idle(p->amac);

    if (p->paused)
        return;

    /* 1. Feed Audio (priority #1 so sound NEVER clicks or starves!) */
    if (p->seek_wait_video && (TickCount() - p->seek_wait_tick) >= 90UL)
        p->seek_wait_video = false;
    if (p->adec && p->amac && !p->a_eof && !p->seek_wait_video) {
        StreamBuf *asb = p->a_sb ? p->a_sb : p->v_sb;
        if (p->aud_is_webm) {
            if (p->seek_aud_target_ms >= 0) {
                uint32_t goal = (uint32_t)p->seek_aud_target_ms;
                for (int skip = 0; skip < 600; skip++) {
                    const uint8_t *pkt = NULL;
                    size_t psz = 0;
                    uint32_t pts = 0;
                    int wr = webm_demux_next_packet(&p->w_demux, asb, &pkt, &psz, &pts);
                    if (wr < 0) {
                        p->a_eof = true;
                        p->seek_aud_target_ms = -1;
                        break;
                    }
                    if (wr == 0)
                        break;
                    if (pts + 20u >= goal) {
                        p->seek_aud_target_ms = -1;
                        aud_mac_flush(p->amac, pts);
                        int frames = aud_dec_decode(p->adec, pkt, psz, p->pcm_tmp, 4096);
                        if (frames > 0)
                            aud_mac_push_pcm(p->amac, p->pcm_tmp, frames);
                        break;
                    }
                    if (pts + 60u >= goal)
                        (void)aud_dec_decode(p->adec, pkt, psz, p->pcm_tmp, 4096);
                }
            }
            if (p->seek_aud_target_ms < 0 && !p->a_eof) {
                for (int burst = 0; burst < 6 && aud_mac_free_frames(p->amac) >= 1024; burst++) {
                    const uint8_t *pkt = NULL;
                    size_t psz = 0;
                    uint32_t pts = 0;
                    int wr = webm_demux_next_packet(&p->w_demux, asb, &pkt, &psz, &pts);
                    if (wr < 0) {
                        p->a_eof = true;
                        break;
                    }
                    if (wr == 0)
                        break;
                    int frames = aud_dec_decode(p->adec, pkt, psz, p->pcm_tmp, 4096);
                    if (frames > 0)
                        aud_mac_push_pcm(p->amac, p->pcm_tmp, frames);
                }
            }
            aud_mac_idle(p->amac);
        } else {
            Mp4Demux *adm = p->a_sb ? &p->a_demux : &p->v_demux;

            for (int burst = 0; burst < 4 && aud_mac_free_frames(p->amac) >= 2048; burst++) {
                if (!ensure_dash_moof(asb, adm, false, &p->a_seg, &p->a_idx, &p->a_moof_ready, &p->a_eof))
                    break;
                if (p->seek_aud_target_ms >= 0 && adm->audio.sample_count > 0) {
                    uint32_t goal = (uint32_t)p->seek_aud_target_ms;
                    p->seek_aud_target_ms = -1;
                    p->a_idx = mp4_track_find_sample_at_ms(&adm->audio, goal);
                    if (p->a_idx < adm->audio.sample_count)
                        aud_mac_flush(p->amac, adm->audio.samples[p->a_idx].pts_ms);
                }
                if (p->a_idx >= adm->audio.sample_count) {
                    if (!adm->fragmented)
                        p->a_eof = true;
                    break;
                }
                const Mp4Sample *s = &adm->audio.samples[p->a_idx];
                const uint8_t *ptr = NULL;
                if (!stream_buf_peek(asb, s->offset, s->size, &ptr)) {
                    if (stream_buf_eof(asb, s->offset))
                        p->a_eof = true;
                    break;
                }
                int frames = aud_dec_decode(p->adec, ptr, s->size, p->pcm_tmp, 4096);
                if (frames > 0)
                    aud_mac_push_pcm(p->amac, p->pcm_tmp, frames);
                p->a_idx++;
            }
            aud_mac_idle(p->amac);
        }
    }

    /* 2. Feed Video synced to master audio clock (at most 1 frame per tick) */
    uint32_t now_ms = rec_player_position_ms(p);
    if (p->vdec && p->v_sb && !p->v_eof) {
        if (ensure_dash_moof(p->v_sb, &p->v_demux, true, &p->v_seg, &p->v_idx, &p->v_moof_ready, &p->v_eof)) {
            if (p->v_idx >= p->v_demux.video.sample_count) {
                if (!p->v_demux.fragmented)
                    p->v_eof = true;
            } else {
                const Mp4Sample *s = &p->v_demux.video.samples[p->v_idx];
                if (p->seek_wait_video || s->pts_ms <= now_ms + 12u) {
                    /* Adaptive G3/slow-CPU frame-sync rescue */
                    int32_t late = (int32_t)now_ms - (int32_t)s->pts_ms;
                    if (late > 300) {
                        vid_dec_set_skip(p->vdec, 2, 1);
                        /* Fast-forward to a newer keyframe if one already passed */
                        uint32_t best_kf = p->v_idx;
                        for (uint32_t k = p->v_idx + 1; k < p->v_demux.video.sample_count; k++) {
                            if (p->v_demux.video.samples[k].pts_ms > now_ms)
                                break;
                            if (p->v_demux.video.samples[k].is_key)
                                best_kf = k;
                        }
                        if (best_kf > p->v_idx) {
                            p->v_idx = best_kf;
                            s = &p->v_demux.video.samples[p->v_idx];
                            vid_dec_reset(p->vdec);
                        }
                    } else if (late > 120) {
                        vid_dec_set_skip(p->vdec, 1, 0);
                    } else if (late < 40) {
                        vid_dec_set_skip(p->vdec, 0, 0);
                    }

                    const uint8_t *ptr = NULL;
                    if (stream_buf_peek(p->v_sb, s->offset, s->size, &ptr)) {
                        VidFrame frame;
                        int rc = vid_dec_decode(p->vdec, ptr, s->size, &frame);
                        p->v_idx++;
                        unsigned long now_tick = TickCount();
                        bool force_paint = (now_tick - p->last_paint_tick) >= 15UL;
                        if (rc == 1 && (late < 200 || force_paint || !p->have_frame)) {
                            int gw_w = p->vid_dst_rect.right - p->vid_dst_rect.left;
                            int gw_h = p->vid_dst_rect.bottom - p->vid_dst_rect.top;
                            if (ensure_gworld(p, gw_w, gw_h)) {
                                PixMapHandle pm = GetGWorldPixMap(p->gw);
                                Ptr base = GetPixBaseAddr(pm);
                                int stride = (**pm).rowBytes & 0x3FFF;
                                if (p->gw_depth == 16)
                                    vid_blit_rgb16(&frame, (uint16_t *)base, stride, gw_w, gw_h);
                                else
                                    vid_blit_rgb32(&frame, (uint32_t *)base, stride, gw_w, gw_h);
                                p->have_frame = true;
                                p->last_paint_tick = now_tick;
                                if (p->seek_wait_video) {
                                    p->seek_wait_video = false;
                                    p->vclock_start_tick = now_tick;
                                }
                                blit_gworld_to_window(p);
                            }
                        }
                    } else if (stream_buf_eof(p->v_sb, s->offset)) {
                        p->v_eof = true;
                    }
                }
            }
        }
    }

    /* 3. Advance StreamBuf sliding windows safely (anchor to lowest active track offset!) */
    if (p->v_sb) {
        if (!p->vdec && p->aud_is_webm && p->w_demux.ok) {
            stream_buf_consume_to(p->v_sb, p->w_demux.cur_off);
        } else {
            uint64_t min_off = UINT64_MAX;
            if (p->vdec && !p->v_eof && p->v_idx < p->v_demux.video.sample_count)
                min_off = p->v_demux.video.samples[p->v_idx].offset;
            if (!p->a_sb && p->adec && !p->a_eof && p->a_idx < p->v_demux.audio.sample_count) {
                uint64_t ao = p->v_demux.audio.samples[p->a_idx].offset;
                if (ao < min_off)
                    min_off = ao;
            }
            if (min_off != UINT64_MAX)
                stream_buf_consume_to(p->v_sb, min_off);
        }
    }
    if (p->a_sb && p->adec && !p->a_eof) {
        if (p->aud_is_webm && p->w_demux.ok)
            stream_buf_consume_to(p->a_sb, p->w_demux.cur_off);
        else if (p->a_idx < p->a_demux.audio.sample_count)
            stream_buf_consume_to(p->a_sb, p->a_demux.audio.samples[p->a_idx].offset);
    }

    /* 4. Update scrub bar every 15 ticks (skipped in fullscreen for max perf!) */
    if (!p->fs_win) {
        unsigned long nt = TickCount();
        if ((nt - p->last_bar_tick) >= 15UL) {
            p->last_bar_tick = nt;
            draw_ctrl_bar(p);
        }
    }

    /* 5. Check end-of-track */
    bool aud_done = !p->amac || (p->a_eof && aud_mac_is_drained(p->amac));
    bool vid_done = !p->vdec || p->v_eof;
    if (aud_done && vid_done && !p->finished_reported) {
        p->finished = true;
    }
}

/* ---- Public API ---- */

void rec_player_global_init(void)
{
    vid_blit_init();
    vid_dec_global_init();
}

RecPlayer *rec_player_new(WindowPtr win, AuNet *net)
{
    RecPlayer *p = au_calloc(sizeof *p);
    p->win = win;
    p->net = net;
    p->seek_aud_target_ms = -1;
    p->volume = 256;
    return p;
}

static void close_fs_win(RecPlayer *p)
{
    if (p->fs_win) {
        DisposeWindow(p->fs_win);
        p->fs_win = NULL;
    }
}

void rec_player_stop(RecPlayer *p)
{
    if (!p)
        return;
    stream_buf_close(p->v_sb);
    p->v_sb = NULL;
    stream_buf_close(p->a_sb);
    p->a_sb = NULL;
    mp4_demux_free(&p->v_demux);
    mp4_demux_free(&p->a_demux);
    webm_demux_free(&p->w_demux);
    p->aud_is_webm = false;
    au_free(p->moov_buf);
    p->moov_buf = NULL;
    vid_dec_close(p->vdec);
    p->vdec = NULL;
    aud_dec_close(p->adec);
    p->adec = NULL;
    aud_mac_close(p->amac);
    p->amac = NULL;
    free_gworld(p);
    close_fs_win(p);

    p->state = PS_IDLE;
    rec_set_counted(p, false);
    p->want_video = false;
    p->want_fullscreen = false;
    p->two_track = false;
    p->paused = false;
    p->finished = false;
    p->finished_reported = false;
    p->seek_aud_target_ms = -1;
    p->seek_wait_video = false;
    p->probe_off = 0;
    p->moov_off = 0;
    p->moov_size = 0;
    p->moov_got = 0;
    p->probe_hops = 0;
    p->label[0] = 0;
    p->status_msg[0] = 0;
    compute_layout(p);
    inval_active(p, &p->rect);
}

void rec_player_free(RecPlayer *p)
{
    if (!p)
        return;
    rec_player_stop(p);
    au_free(p);
}

bool rec_player_play_stream(RecPlayer *p, const RecStreamSpec *spec, const Rect *player_rect)
{
    if (!p || !spec || !spec->primary_url || !spec->primary_url[0] || !player_rect)
        return false;
    rec_player_stop(p);
    p->rect = *player_rect;
    compute_layout(p);

    const char *ua = (spec->user_agent && spec->user_agent[0]) ? spec->user_agent : "Recordilla/0.1 (Mac OS 9)";
    bool has_aud = (spec->audio_url && spec->audio_url[0]);

    p->want_video = spec->want_video;
    p->want_fullscreen = spec->want_video && spec->fullscreen;
    p->two_track = spec->want_video && has_aud;
    snprintf(p->label, sizeof p->label, "%s",
             (spec->title && spec->title[0]) ? spec->title : (spec->want_video ? "Stream" : "AAC Audio"));

    if (p->two_track) {
        p->v_sb = stream_buf_open_url(p->net, spec->primary_url, ua, spec->primary_len, kVidWinCap);
        p->a_sb = stream_buf_open_url(p->net, spec->audio_url, ua, spec->audio_len, kAudWinCap);
        if (!p->v_sb || !p->a_sb) {
            rec_player_stop(p);
            set_error(p, "Could not open 2-track DASH stream.");
            return false;
        }
        p->state = PS_PROBE_DASH;
        rec_set_counted(p, true);
        set_status(p, "Connecting to DASH stream...");
    } else if (!spec->want_video) {
        /* Audio-only stream: probe moov/ebml first; auto-switches to DASH sidx if fragmented! */
        p->v_sb = stream_buf_open_url(p->net, spec->primary_url, ua, spec->primary_len, kAudWinCap);
        if (!p->v_sb) {
            set_error(p, "Could not open audio stream.");
            return false;
        }
        p->state = PS_PROBE_MOOV;
        rec_set_counted(p, true);
        set_status(p, "Connecting to audio stream...");
    } else {
        p->v_sb = stream_buf_open_url(p->net, spec->primary_url, ua, spec->primary_len, kVidWinCap);
        if (!p->v_sb) {
            set_error(p, "Could not open media stream.");
            return false;
        }
        p->state = PS_PROBE_MOOV;
        rec_set_counted(p, true);
        set_status(p, "Connecting to media stream...");
    }
    return true;
}

bool rec_player_play_file(RecPlayer *p, const FSSpec *spec, bool fullscreen, const Rect *player_rect)
{
    if (!p || !spec || !player_rect)
        return false;
    rec_player_stop(p);
    p->rect = *player_rect;
    compute_layout(p);

    p->want_video = true;
    p->want_fullscreen = fullscreen;
    snprintf(p->label, sizeof p->label, "Local File");
    p->v_sb = stream_buf_open_mac_file(spec, kVidWinCap);
    if (!p->v_sb) {
        set_error(p, "Could not open local file.");
        return false;
    }
    p->state = PS_PROBE_MOOV;
    rec_set_counted(p, true);
    set_status(p, "Opening file...");
    return true;
}

void rec_player_toggle_pause(RecPlayer *p)
{
    if (!p || p->state != PS_PLAYING)
        return;
    p->paused = !p->paused;
    if (p->amac)
        aud_mac_set_paused(p->amac, p->paused);
    else if (p->paused)
        p->vclock_base_ms = rec_player_position_ms(p);
    else
        p->vclock_start_tick = TickCount();
    draw_ctrl_bar(p);
}

void rec_player_seek_ms(RecPlayer *p, uint32_t target_ms)
{
    if (!p || p->state != PS_PLAYING)
        return;
    uint32_t dur = rec_player_duration_ms(p);
    if (dur > 0 && target_ms > dur)
        target_ms = dur;

    uint32_t actual_ms = target_ms;
    p->finished = false;
    p->finished_reported = false;
    p->seek_aud_target_ms = -1;
    p->seek_wait_video = false;

    if (p->aud_is_webm && !p->vdec) {
        StreamBuf *asb = p->a_sb ? p->a_sb : p->v_sb;
        uint32_t a_act = target_ms;
        uint64_t off = webm_demux_seek_ms(&p->w_demux, asb, target_ms, &a_act);
        p->a_eof = false;
        p->seek_aud_target_ms = (int32_t)target_ms;
        actual_ms = target_ms;
        if (asb)
            stream_buf_seek(asb, off);
    } else if (!p->v_demux.fragmented && p->v_sb) {
        uint64_t seek_off = UINT64_MAX;
        if (p->vdec && p->v_demux.video.present) {
            p->v_idx = mp4_track_find_nearest_keyframe(&p->v_demux.video, target_ms);
            actual_ms = p->v_demux.video.samples[p->v_idx].pts_ms;
            p->v_eof = false;
            seek_off = p->v_demux.video.samples[p->v_idx].offset;
            p->seek_wait_video = true;
            p->seek_wait_tick = TickCount();
        }
        if (p->adec && p->v_demux.audio.present) {
            p->a_idx = mp4_track_find_sample_at_ms(&p->v_demux.audio, actual_ms);
            p->a_eof = false;
            actual_ms = p->v_demux.audio.samples[p->a_idx].pts_ms;
            uint64_t ao = p->v_demux.audio.samples[p->a_idx].offset;
            if (ao < seek_off)
                seek_off = ao;
        }
        if (seek_off != UINT64_MAX)
            stream_buf_seek(p->v_sb, seek_off);
    } else {
        if (p->vdec && p->v_sb && p->v_demux.fragmented && p->v_demux.sidx_count > 0) {
            int seg = mp4_demux_find_nearest_sidx(&p->v_demux, target_ms);
            if (seg < 0)
                seg = 0;
            p->v_seg = seg;
            p->v_idx = 0;
            p->v_moof_ready = false;
            p->v_eof = false;
            actual_ms = p->v_demux.sidx_segs[seg].start_ms;
            stream_buf_seek(p->v_sb, p->v_demux.sidx_segs[seg].offset);
            p->seek_wait_video = true;
            p->seek_wait_tick = TickCount();
        }
        if (p->adec) {
            StreamBuf *asb = p->a_sb ? p->a_sb : p->v_sb;
            if (p->aud_is_webm && asb) {
                uint32_t aud_goal = p->vdec ? actual_ms : target_ms;
                uint32_t a_act = aud_goal;
                uint64_t off = webm_demux_seek_ms(&p->w_demux, asb, aud_goal, &a_act);
                p->a_eof = false;
                p->seek_aud_target_ms = (int32_t)aud_goal;
                actual_ms = aud_goal;
                stream_buf_seek(asb, off);
            } else {
                Mp4Demux *adm = p->a_sb ? &p->a_demux : &p->v_demux;
                if (asb && adm->fragmented && adm->sidx_count > 0) {
                    uint32_t aud_goal = p->vdec ? actual_ms : target_ms;
                    int seg = mp4_demux_find_sidx_at_ms(adm, aud_goal);
                    if (seg < 0)
                        seg = 0;
                    p->a_seg = seg;
                    p->a_idx = 0;
                    p->a_moof_ready = false;
                    p->a_eof = false;
                    p->seek_aud_target_ms = (int32_t)aud_goal;
                    actual_ms = aud_goal;
                    stream_buf_seek(asb, adm->sidx_segs[seg].offset);
                }
            }
        }
    }

    if (p->vdec)
        vid_dec_reset(p->vdec);
    if (p->adec)
        aud_dec_reset(p->adec);
    if (p->amac)
        aud_mac_flush(p->amac, actual_ms);
    p->vclock_base_ms = actual_ms;
    p->vclock_start_tick = TickCount();
    draw_ctrl_bar(p);
}

void rec_player_set_volume(RecPlayer *p, uint16_t vol_0_256)
{
    if (!p)
        return;
    if (vol_0_256 > 256)
        vol_0_256 = 256;
    p->volume = vol_0_256;
    if (p->amac)
        aud_mac_set_volume(p->amac, vol_0_256);
}

uint16_t rec_player_volume(const RecPlayer *p) { return p ? p->volume : 256; }

void rec_player_set_fullscreen(RecPlayer *p, bool on)
{
    if (!p || !p->vdec || p->state != PS_PLAYING)
        return;
    bool cur = (p->fs_win != NULL);
    if (on == cur)
        return;

    if (on) {
        Rect sr = qd.screenBits.bounds;
        Rect fr = {(short)(sr.top + 20), sr.left, sr.bottom, sr.right};
        WindowPtr fw = NewCWindow(NULL, &fr, (ConstStr255Param) "\pRecordilla Fullscreen", true, kPlainDBoxProc,
                                  (WindowPtr)-1, false, 0);
        if (!fw)
            return;
        p->fs_win = fw;
        SelectWindow(fw);
        free_gworld(p);
        compute_layout(p);
        Rect fb;
        GetWindowPortBounds(fw, &fb);
        draw_canvas(p, fw, &fb);
    } else {
        close_fs_win(p);
        free_gworld(p);
        compute_layout(p);
        draw_canvas(p, p->win, &p->rect);
    }
}

bool rec_player_is_fullscreen(const RecPlayer *p) { return p && p->fs_win != NULL; }

void rec_player_set_rect(RecPlayer *p, const Rect *player_rect)
{
    if (!p || !player_rect)
        return;
    p->rect = *player_rect;
    compute_layout(p);
}

void rec_player_set_clip(RecPlayer *p, const Rect *clip_rect)
{
    if (!p)
        return;
    if (clip_rect) {
        p->clip_rect = *clip_rect;
        p->has_clip = true;
    } else {
        p->has_clip = false;
    }
}

void rec_player_idle(RecPlayer *p)
{
    if (!p || p->state == PS_IDLE || p->state == PS_ERROR)
        return;

    if (p->v_sb)
        stream_buf_idle(p->v_sb);
    if (p->a_sb)
        stream_buf_idle(p->a_sb);

    if (p->state == PS_PROBE_MOOV)
        step_probe_moov(p);
    else if (p->state == PS_PROBE_DASH)
        step_probe_dash(p);
    else if (p->state == PS_PLAYING)
        step_playing(p);
}

void rec_player_draw(RecPlayer *p)
{
    if (!p || !p->win || p->state == PS_IDLE)
        return;
    compute_layout(p);
    draw_canvas(p, p->win, &p->rect);
}

bool rec_player_event(RecPlayer *p, const EventRecord *ev)
{
    if (!p || !ev)
        return false;

    if (p->fs_win) {
        if (ev->what == updateEvt && (WindowPtr)ev->message == p->fs_win) {
            BeginUpdate(p->fs_win);
            Rect fb;
            GetWindowPortBounds(p->fs_win, &fb);
            compute_layout(p);
            draw_canvas(p, p->fs_win, &fb);
            EndUpdate(p->fs_win);
            return true;
        }
        if (ev->what == keyDown || ev->what == autoKey) {
            unsigned char ch = (unsigned char)(ev->message & charCodeMask);
            if (ch == 0x1B || ((ev->modifiers & cmdKey) && (ch == 'f' || ch == 'F'))) {
                rec_player_set_fullscreen(p, false);
                return true;
            }
            if ((ev->modifiers & cmdKey) == 0) {
                if (ch == ' ') {
                    rec_player_toggle_pause(p);
                    return true;
                }
                if (ch == 0x1C) { /* Left arrow: -10s */
                    uint32_t cur = rec_player_position_ms(p);
                    rec_player_seek_ms(p, cur > 10000u ? cur - 10000u : 0);
                    return true;
                }
                if (ch == 0x1D) { /* Right arrow: +10s */
                    rec_player_seek_ms(p, rec_player_position_ms(p) + 10000u);
                    return true;
                }
                if (ch == 0x1E || ch == '+' || ch == '=') { /* Up / +: volume up */
                    rec_player_set_volume(p, (uint16_t)(p->volume + 32 > 256 ? 256 : p->volume + 32));
                    return true;
                }
                if (ch == 0x1F || ch == '-') { /* Down / -: volume down */
                    rec_player_set_volume(p, p->volume > 32 ? (uint16_t)(p->volume - 32) : 0);
                    return true;
                }
            }
        }
        if (ev->what == mouseDown)
            return true; /* Keyboard-only in fullscreen; no UI bar */
    }

    if (ev->what == mouseDown) {
        WindowPtr aw = active_win(p);
        WindowPtr hw = NULL;
        short part = FindWindow(ev->where, &hw);
        if (hw != aw || part != inContent)
            return false;

        GrafPtr saved;
        GetPort(&saved);
        SetPort((GrafPtr)aw);
        Point pt = ev->where;
        GlobalToLocal(&pt);
        SetPort(saved);

        if (!p->fs_win && p->has_clip && !PtInRect(pt, &p->clip_rect))
            return false;

        if (!PtInRect(pt, &p->r_bar))
            return p->fs_win != NULL;

        if (PtInRect(pt, &p->r_btn_play)) {
            rec_player_toggle_pause(p);
            return true;
        }
        if (p->r_btn_fs.right > p->r_btn_fs.left && PtInRect(pt, &p->r_btn_fs)) {
            rec_player_set_fullscreen(p, !p->fs_win);
            return true;
        }
        if (PtInRect(pt, &p->r_btn_vol_dn)) {
            rec_player_set_volume(p, p->volume > 32 ? (uint16_t)(p->volume - 32) : 0);
            return true;
        }
        if (PtInRect(pt, &p->r_btn_vol_up)) {
            rec_player_set_volume(p, (uint16_t)(p->volume + 32 > 256 ? 256 : p->volume + 32));
            return true;
        }
        Rect scrub_hit = {(short)(p->r_bar.top + 2), (short)(p->r_scrub.left - 2), (short)(p->r_bar.bottom - 2),
                          (short)(p->r_scrub.right + 2)};
        if (PtInRect(pt, &scrub_hit) && p->state == PS_PLAYING) {
            uint32_t dur = rec_player_duration_ms(p);
            short track_left = (short)(p->r_scrub.left + 1);
            short w = (short)(p->r_scrub.right - p->r_scrub.left - 2);
            if (dur > 0 && w > 0) {
                /* Live scrub while mouse held */
                GrafPtr sv2;
                GetPort(&sv2);
                SetPort((GrafPtr)aw);
                long rel = pt.h - track_left;
                if (rel < 0)
                    rel = 0;
                if (rel > w)
                    rel = w;
                uint32_t target = (uint32_t)(((uint64_t)rel * (uint64_t)dur) / (uint64_t)w);
                while (StillDown()) {
                    Point mp;
                    GetMouse(&mp);
                    rel = mp.h - track_left;
                    if (rel < 0)
                        rel = 0;
                    if (rel > w)
                        rel = w;
                    target = (uint32_t)(((uint64_t)rel * (uint64_t)dur) / (uint64_t)w);
                }
                SetPort(sv2);
                rec_player_seek_ms(p, target);
            }
            return true;
        }
        return true;
    }

    return false;
}

bool rec_player_is_active(const RecPlayer *p) { return p && p->state != PS_IDLE; }
bool rec_player_any_active(void) { return g_rec_active_players > 0; }
bool rec_player_is_busy(const RecPlayer *p) { return p && (p->state != PS_IDLE && p->state != PS_ERROR); }
bool rec_player_is_playing(const RecPlayer *p) { return p && p->state == PS_PLAYING; }
bool rec_player_is_video_active(const RecPlayer *p) { return p && p->state == PS_PLAYING && p->vdec != NULL; }

bool rec_player_needs_net(const RecPlayer *p)
{
    if (!p)
        return false;
    if (p->state == PS_PROBE_MOOV || p->state == PS_PROBE_DASH)
        return true;
    if (p->state == PS_PLAYING) {
        if (p->v_sb && stream_buf_is_fetching(p->v_sb)) {
            if (p->v_idx < p->v_demux.video.sample_count) {
                if (stream_buf_buffered_ahead(p->v_sb, p->v_demux.video.samples[p->v_idx].offset) < 131072u)
                    return true;
            } else if (p->aud_is_webm && !p->a_sb) {
                if (stream_buf_buffered_ahead(p->v_sb, p->w_demux.cur_off) < 32768u)
                    return true;
            } else if (!p->a_sb && p->a_idx < p->v_demux.audio.sample_count) {
                if (stream_buf_buffered_ahead(p->v_sb, p->v_demux.audio.samples[p->a_idx].offset) < 65536u)
                    return true;
            }
        }
        if (p->a_sb && stream_buf_is_fetching(p->a_sb)) {
            if (p->aud_is_webm) {
                if (stream_buf_buffered_ahead(p->a_sb, p->w_demux.cur_off) < 32768u)
                    return true;
            } else if (p->a_idx < p->a_demux.audio.sample_count &&
                       stream_buf_buffered_ahead(p->a_sb, p->a_demux.audio.samples[p->a_idx].offset) < 65536u) {
                return true;
            }
        }
    }
    return false;
}

bool rec_player_consume_finished(RecPlayer *p)
{
    if (!p || !p->finished || p->finished_reported)
        return false;
    p->finished = false;
    p->finished_reported = true;
    return true;
}

const char *rec_player_status(const RecPlayer *p) { return p ? p->status_msg : ""; }

uint32_t rec_player_position_ms(RecPlayer *p)
{
    if (!p || p->state != PS_PLAYING)
        return 0;
    if (p->amac)
        return aud_mac_clock_ms(p->amac);
    if (p->paused)
        return p->vclock_base_ms;
    unsigned long dt = TickCount() - p->vclock_start_tick;
    return p->vclock_base_ms + (uint32_t)(((uint64_t)dt * 1000ULL) / 60ULL);
}

uint32_t rec_player_duration_ms(const RecPlayer *p)
{
    if (!p)
        return 0;
    uint32_t dv = p->v_demux.duration_ms;
    uint32_t da = p->a_demux.duration_ms;
    uint32_t dw = p->aud_is_webm ? p->w_demux.duration_ms : 0;
    uint32_t m = dv >= da ? dv : da;
    return m >= dw ? m : dw;
}
