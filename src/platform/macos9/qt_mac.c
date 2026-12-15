/* Embedded QuickTime 6 movie player for Aura on Mac OS 9. See qt_mac.h. */
#include "qt_mac.h"

#include "mac.h"
#include "media/hls.h"
#include "media/mp4ref.h"
#include "net/net.h"

#include <stdio.h>
#include <string.h>

/* ---- QuickTimeLib dynamic bindings (Apple Movies.h / PowerPC CFM) ---- */

typedef void *AuQtMovie;
typedef void *AuQtMC;
typedef SInt32 AuQtCompResult;

enum {
    kAuQtNewMovieActive = 1 << 0,
    kAuQtNewMovieAsyncOK = 1 << 8,
    kAuQtMovieInDataForkResID = -1,
    kAuQtLoadStatePlayable = 10000L,
    kAuQtMcTopLeftMovie = 1 << 0,
    kAuQtMcScaleMovieToFit = 1 << 1,
    kAuQtMcActionPlay = 8
};

typedef pascal OSErr (*QtEnterMoviesProc)(void);
typedef pascal void (*QtExitMoviesProc)(void);
typedef pascal OSErr (*QtOpenMovieFileProc)(const FSSpec *fileSpec, short *resRefNum, SInt8 permission);
typedef pascal OSErr (*QtCloseMovieFileProc)(short resRefNum);
typedef pascal OSErr (*QtNewMovieFromFileProc)(AuQtMovie *theMovie, short resRefNum, short *resId, StringPtr resName,
                                               short newMovieFlags, Boolean *dataRefWasChanged);
typedef pascal OSErr (*QtNewMovieFromHandleProc)(AuQtMovie *theMovie, Handle h, short newMovieFlags,
                                                 Boolean *dataRefWasChanged);
typedef pascal long (*QtGetMovieLoadStateProc)(AuQtMovie theMovie);
typedef pascal void (*QtDisposeMovieProc)(AuQtMovie theMovie);
typedef pascal void (*QtSetMovieGWorldProc)(AuQtMovie theMovie, CGrafPtr port, GDHandle gdh);
typedef pascal void (*QtStopMovieProc)(AuQtMovie theMovie);
typedef pascal Boolean (*QtIsMovieDoneProc)(AuQtMovie theMovie);
typedef pascal void (*QtMoviesTaskProc)(AuQtMovie theMovie, long maxMilliSecsToUse);
typedef pascal AuQtMC (*QtNewMovieControllerProc)(AuQtMovie theMovie, const Rect *movieRect, long someFlags);
typedef pascal void (*QtDisposeMovieControllerProc)(AuQtMC mc);
typedef pascal AuQtCompResult (*QtMCIsPlayerEventProc)(AuQtMC mc, const EventRecord *e);
typedef pascal AuQtCompResult (*QtMCIdleProc)(AuQtMC mc);
typedef pascal AuQtCompResult (*QtMCDrawProc)(AuQtMC mc, WindowPtr w);
typedef pascal AuQtCompResult (*QtMCActivateProc)(AuQtMC mc, WindowPtr w, Boolean activate);
typedef pascal AuQtCompResult (*QtMCSetControllerBoundsRectProc)(AuQtMC mc, const Rect *bounds);
typedef pascal AuQtCompResult (*QtMCSetVisibleProc)(AuQtMC mc, Boolean visible);
typedef pascal AuQtCompResult (*QtMCSetClipProc)(AuQtMC mc, RgnHandle theClip, RgnHandle movieClip);
typedef pascal AuQtCompResult (*QtMCDoActionProc)(AuQtMC mc, short action, void *params);

static struct {
    bool tried;
    bool ok;
    long version;
    int active_players;
    uint32_t seq;
    QtEnterMoviesProc EnterMovies;
    QtExitMoviesProc ExitMovies;
    QtOpenMovieFileProc OpenMovieFile;
    QtCloseMovieFileProc CloseMovieFile;
    QtNewMovieFromFileProc NewMovieFromFile;
    QtNewMovieFromHandleProc NewMovieFromHandle;
    QtGetMovieLoadStateProc GetMovieLoadState;
    QtDisposeMovieProc DisposeMovie;
    QtSetMovieGWorldProc SetMovieGWorld;
    QtStopMovieProc StopMovie;
    QtIsMovieDoneProc IsMovieDone;
    QtMoviesTaskProc MoviesTask;
    QtNewMovieControllerProc NewMovieController;
    QtDisposeMovieControllerProc DisposeMovieController;
    QtMCIsPlayerEventProc MCIsPlayerEvent;
    QtMCIdleProc MCIdle;
    QtMCDrawProc MCDraw;
    QtMCActivateProc MCActivate;
    QtMCSetControllerBoundsRectProc MCSetControllerBoundsRect;
    QtMCSetVisibleProc MCSetVisible;
    QtMCSetClipProc MCSetClip;
    QtMCDoActionProc MCDoAction;
} QT;

static Ptr find_sym(ConnectionID conn, const unsigned char *name)
{
    Ptr sym = NULL;
    SymClass cls;
    if (FindSymbol(conn, (ConstStr255Param)name, &sym, &cls) != noErr)
        return NULL;
    return sym;
}

void mac_qt_init(void)
{
    if (QT.tried)
        return;
    QT.tried = true;

    long ver = 0;
    if (Gestalt('qtim', &ver) != noErr || ver == 0)
        return;
    QT.version = ver;

    ConnectionID conn;
    Ptr main_addr = NULL;
    Str255 err;
    if (GetSharedLibrary((ConstStr63Param) "\pQuickTimeLib", kPowerPCArch, kReferenceCFrag, &conn, &main_addr, err) !=
        noErr)
        return;

    QT.EnterMovies = (QtEnterMoviesProc)find_sym(conn, (const unsigned char *)"\pEnterMovies");
    QT.ExitMovies = (QtExitMoviesProc)find_sym(conn, (const unsigned char *)"\pExitMovies");
    QT.OpenMovieFile = (QtOpenMovieFileProc)find_sym(conn, (const unsigned char *)"\pOpenMovieFile");
    QT.CloseMovieFile = (QtCloseMovieFileProc)find_sym(conn, (const unsigned char *)"\pCloseMovieFile");
    QT.NewMovieFromFile = (QtNewMovieFromFileProc)find_sym(conn, (const unsigned char *)"\pNewMovieFromFile");
    QT.NewMovieFromHandle = (QtNewMovieFromHandleProc)find_sym(conn, (const unsigned char *)"\pNewMovieFromHandle");
    QT.GetMovieLoadState = (QtGetMovieLoadStateProc)find_sym(conn, (const unsigned char *)"\pGetMovieLoadState");
    QT.DisposeMovie = (QtDisposeMovieProc)find_sym(conn, (const unsigned char *)"\pDisposeMovie");
    QT.SetMovieGWorld = (QtSetMovieGWorldProc)find_sym(conn, (const unsigned char *)"\pSetMovieGWorld");
    QT.StopMovie = (QtStopMovieProc)find_sym(conn, (const unsigned char *)"\pStopMovie");
    QT.IsMovieDone = (QtIsMovieDoneProc)find_sym(conn, (const unsigned char *)"\pIsMovieDone");
    QT.MoviesTask = (QtMoviesTaskProc)find_sym(conn, (const unsigned char *)"\pMoviesTask");
    QT.NewMovieController = (QtNewMovieControllerProc)find_sym(conn, (const unsigned char *)"\pNewMovieController");
    QT.DisposeMovieController =
        (QtDisposeMovieControllerProc)find_sym(conn, (const unsigned char *)"\pDisposeMovieController");
    QT.MCIsPlayerEvent = (QtMCIsPlayerEventProc)find_sym(conn, (const unsigned char *)"\pMCIsPlayerEvent");
    QT.MCIdle = (QtMCIdleProc)find_sym(conn, (const unsigned char *)"\pMCIdle");
    QT.MCDraw = (QtMCDrawProc)find_sym(conn, (const unsigned char *)"\pMCDraw");
    QT.MCActivate = (QtMCActivateProc)find_sym(conn, (const unsigned char *)"\pMCActivate");
    QT.MCSetControllerBoundsRect =
        (QtMCSetControllerBoundsRectProc)find_sym(conn, (const unsigned char *)"\pMCSetControllerBoundsRect");
    QT.MCSetVisible = (QtMCSetVisibleProc)find_sym(conn, (const unsigned char *)"\pMCSetVisible");
    QT.MCSetClip = (QtMCSetClipProc)find_sym(conn, (const unsigned char *)"\pMCSetClip");
    QT.MCDoAction = (QtMCDoActionProc)find_sym(conn, (const unsigned char *)"\pMCDoAction");

    if (!QT.EnterMovies || !QT.ExitMovies || !QT.OpenMovieFile || !QT.CloseMovieFile || !QT.NewMovieFromFile ||
        !QT.DisposeMovie || !QT.SetMovieGWorld || !QT.NewMovieController || !QT.DisposeMovieController ||
        !QT.MCIsPlayerEvent || !QT.MCIdle || !QT.MCDraw || !QT.MCSetControllerBoundsRect || !QT.MCSetVisible)
        return;

    if (QT.EnterMovies() != noErr)
        return;

    QT.ok = true;
}

void mac_qt_quit(void)
{
    if (QT.ok && QT.ExitMovies) {
        QT.ExitMovies();
        QT.ok = false;
    }
}

bool mac_qt_available(void)
{
    return QT.ok;
}

bool mac_qt_any_active(void)
{
    return QT.active_players > 0;
}

/* ---- Per-window player ---- */

typedef enum { QT_IDLE = 0, QT_FETCHING, QT_PLAYING, QT_ERROR } QtState;

#define QT_CHUNK_BYTES (512u * 1024u)       /* bounded Range chunk size (bypasses YouTube throttle) */
#define QT_WEBM_SELF_MAX (32u * 1024u * 1024u) /* max WebM buffered locally as offline self-contained .mov */
#define QT_DIRECT_MAX (16u * 1024u * 1024u)    /* max direct HTTP/HTTPS audio/media temp file */

struct MacQtPlayer {
    WindowPtr win;
    QtState state;
    bool counted; /* included in QT.active_players */

    /* Placement */
    AuIRect doc_rect;
    AuIRect page_rect;
    int scroll_x, scroll_y;
    AuIRect win_rect;
    AuIRect clip_rect;
    AuIRect applied_win;
    AuIRect applied_clip;
    bool mc_visible;

    /* HTTP moov fetch */
    char *url;
    char *final_url;
    AuHttpTransfer *xfer;
    bool expect_range;
    int range_jumps;
    AuMp4MoovScan scan;

    /* Bounded Range + local self-contained .mov streaming (for WebM Opus) */
    int64_t pending_range_end; /* -1 for open-ended Range, >=0 for bounded Range */
    bool webm_ranged;          /* fetching WebM in 512 KB bounded Range chunks */
    bool webm_no_range;        /* server ignored Range; read sequentially */
    uint64_t webm_chunk_start; /* scan.pos when current bounded chunk started */
    uint64_t webm_status_kb;   /* last KB value shown in status overlay */
    short webm_fref;           /* open temp self-contained .mov data fork ref (0 if closed) */
    uint64_t webm_written;     /* pure Opus bytes flushed to webm_fref after 28B header */
    uint8_t webm_wbuf[16384];  /* write coalescing buffer for pure Opus packets */
    size_t webm_wbuf_len;
    bool webm_disk_err;
    bool tmp_is_self_mov;      /* true when tmp_spec is a complete self-contained .mov */

    /* Deferred transitions fired from mac_qt_idle (never re-entering au_net_pump) */
    bool pending_range;
    uint64_t pending_range_off;
    bool pending_open;
    bool pending_fail;

    /* QuickTime state */
    AuQtMovie movie;
    AuQtMC mc;
    bool auto_started;
    bool has_tmp_file;
    FSSpec tmp_spec;

    /* Retained raw moov + stream size for File > Save Page As (offline .mov) */
    uint8_t *saved_moov;
    size_t saved_moov_len;
    uint64_t saved_total_size;

    /* Async background Save-as-.mov transfer (for MP4 / DASH streams) */
    bool saving;
    FSSpec save_spec;
    short save_fref;
    uint64_t save_written;
    uint64_t save_total;
    uint64_t save_chunk_start;
    bool save_expect_range;
    bool save_no_range;
    bool save_pending_next;
    bool save_pending_finish;
    bool save_pending_fail;
    char save_err[128];
    AuHttpTransfer *save_xfer;

    /* HLS (.m3u8) multi-segment HTTP/HTTPS streaming state */
    bool hls_mode;
    bool hls_is_vod;
    uint32_t hls_target_dur_s;
    char *hls_media_url;
    AuHlsPlaylist hls_pl;
    int hls_next_idx;
    uint64_t hls_last_seq;
    bool hls_have_seq;
    unsigned long hls_refresh_tick;
    AuHttpTransfer *hls_xfer;
    bool hls_fetching_pl;
    AuBuf hls_buf;
    char *hls_xfer_final_url;
    bool hls_pending_pl_done;
    bool hls_pending_seg_done;
    bool hls_pending_err;
    char hls_err[128];
    AuQtMovie hls_next_movie;
    bool hls_has_next_file;
    FSSpec hls_next_spec;

    /* Direct HTTP/HTTPS temp-file playback (MP3, WAV, AIFF, M4A, Spotify previews) */
    bool direct_mode;
    short direct_fref;
    uint64_t direct_written;
    uint64_t direct_total;
    uint64_t direct_status_kb;
    char direct_mime[48];
    bool direct_pending_open;
    bool direct_pending_fail;
    char direct_err[128];

    char status_msg[128];
};

static Rect to_qd_rect(AuIRect r)
{
    Rect q;
    SetRect(&q, (short)r.x0, (short)r.y0, (short)r.x1, (short)r.y1);
    return q;
}

static bool rect_eq(AuIRect a, AuIRect b)
{
    return a.x0 == b.x0 && a.y0 == b.y0 && a.x1 == b.x1 && a.y1 == b.y1;
}

static bool is_http_url(const char *u)
{
    return u && strlen(u) >= 7 && au_ieq(u, 7, "http://", 7);
}

static bool is_http_or_https_url(const char *u)
{
    return is_http_url(u) || (u && strlen(u) >= 8 && au_ieq(u, 8, "https://", 8));
}

static bool url_has_ci_suffix(const char *url, const char *sfx)
{
    if (!url || !sfx)
        return false;
    size_t ulen = 0;
    while (url[ulen] && url[ulen] != '?' && url[ulen] != '#')
        ulen++;
    size_t xlen = strlen(sfx);
    if (ulen < xlen)
        return false;
    return au_ieq(url + ulen - xlen, xlen, sfx, xlen);
}

static bool url_contains_ci(const char *url, const char *needle)
{
    if (!url || !needle || !needle[0])
        return false;
    size_t ulen = strlen(url), nlen = strlen(needle);
    if (nlen > ulen)
        return false;
    for (size_t i = 0; i + nlen <= ulen; i++) {
        if (au_ieq(url + i, nlen, needle, nlen))
            return true;
    }
    return false;
}

static bool mime_starts_with(const char *m, const char *pfx)
{
    size_t pl = strlen(pfx);
    return m && strlen(m) >= pl && au_ieq(m, pl, pfx, pl);
}

static bool is_direct_audio_url(const char *url)
{
    return url_has_ci_suffix(url, ".mp3") || url_has_ci_suffix(url, ".wav") || url_has_ci_suffix(url, ".aif") ||
           url_has_ci_suffix(url, ".aiff") || url_contains_ci(url, "/mp3-preview/") ||
           url_contains_ci(url, "scdn.co/");
}

static void set_counted(MacQtPlayer *q, bool on)
{
    if (q->counted == on)
        return;
    q->counted = on;
    QT.active_players += on ? 1 : -1;
}

static void inval_clip(MacQtPlayer *q)
{
    if (!q->win || au_irect_empty(q->clip_rect))
        return;
    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)q->win);
    Rect r = to_qd_rect(q->clip_rect);
    InvalRect(&r);
    SetPort(saved);
}

static void compute_rects(MacQtPlayer *q)
{
    q->win_rect.x0 = q->page_rect.x0 + q->doc_rect.x0 - q->scroll_x;
    q->win_rect.y0 = q->page_rect.y0 + q->doc_rect.y0 - q->scroll_y;
    q->win_rect.x1 = q->page_rect.x0 + q->doc_rect.x1 - q->scroll_x;
    q->win_rect.y1 = q->page_rect.y0 + q->doc_rect.y1 - q->scroll_y;
    q->clip_rect = au_irect_intersect(q->win_rect, q->page_rect);
}

static void apply_mc_geometry(MacQtPlayer *q, bool force)
{
    if (!q->mc)
        return;
    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)q->win);

    bool vis = !au_irect_empty(q->clip_rect);
    if (!vis) {
        if (q->mc_visible || force) {
            QT.MCSetVisible(q->mc, false);
            q->mc_visible = false;
        }
        SetPort(saved);
        return;
    }

    if (force || !rect_eq(q->win_rect, q->applied_win)) {
        Rect wr = to_qd_rect(q->win_rect);
        QT.MCSetControllerBoundsRect(q->mc, &wr);
        q->applied_win = q->win_rect;
    }
    if (QT.MCSetClip && (force || !rect_eq(q->clip_rect, q->applied_clip))) {
        RgnHandle rgn = NewRgn();
        if (rgn) {
            Rect cr = to_qd_rect(q->clip_rect);
            RectRgn(rgn, &cr);
            QT.MCSetClip(q->mc, rgn, rgn);
            DisposeRgn(rgn);
        }
        q->applied_clip = q->clip_rect;
    }
    if (!q->mc_visible || force) {
        QT.MCSetVisible(q->mc, true);
        q->mc_visible = true;
    }
    SetPort(saved);
}

static void close_webm_temp(MacQtPlayer *q, bool delete_file)
{
    if (q->webm_fref) {
        FSClose(q->webm_fref);
        q->webm_fref = 0;
    }
    if (delete_file && q->has_tmp_file) {
        FSpDelete(&q->tmp_spec);
        q->has_tmp_file = false;
        q->tmp_is_self_mov = false;
    }
    q->webm_written = 0;
    q->webm_wbuf_len = 0;
    q->webm_disk_err = false;
}

static bool open_webm_temp(MacQtPlayer *q)
{
    short vref = 0;
    long dir = 0;
    OSErr err = FindFolder(-32768, 'temp', true, &vref, &dir);
    if (err != noErr)
        err = FindFolder(-32768, kDesktopFolderType, true, &vref, &dir);
    if (err != noErr)
        return false;

    char cname[32];
    QT.seq++;
    snprintf(cname, sizeof cname, "MillaVid%lu.mov", (unsigned long)QT.seq);
    Str255 pname;
    mac_pstr(cname, pname);

    FSSpec spec;
    err = FSMakeFSSpec(vref, dir, pname, &spec);
    if (err == noErr)
        FSpDelete(&spec);
    else if (err != fnfErr)
        return false;

    if (FSpCreate(&spec, 'TVOD', 'MooV', smSystemScript) != noErr)
        return false;
    short ref = 0;
    if (FSpOpenDF(&spec, fsRdWrPerm, &ref) != noErr) {
        FSpDelete(&spec);
        return false;
    }
    uint8_t hdr[AU_MP4_SELF_MOV_HDR_LEN];
    au_mp4_write_self_mov_hdr(hdr, 0);
    long cnt = (long)sizeof hdr;
    if (FSWrite(ref, &cnt, hdr) != noErr || cnt != (long)sizeof hdr) {
        FSClose(ref);
        FSpDelete(&spec);
        return false;
    }
    q->tmp_spec = spec;
    q->has_tmp_file = true;
    q->webm_fref = ref;
    q->webm_written = 0;
    q->webm_wbuf_len = 0;
    q->webm_disk_err = false;
    q->tmp_is_self_mov = false;
    return true;
}

static bool flush_webm_wbuf(MacQtPlayer *q)
{
    if (!q->webm_fref || q->webm_wbuf_len == 0)
        return true;
    long cnt = (long)q->webm_wbuf_len;
    OSErr err = FSWrite(q->webm_fref, &cnt, q->webm_wbuf);
    if (err != noErr || cnt != (long)q->webm_wbuf_len) {
        close_webm_temp(q, true);
        q->webm_disk_err = true;
        return false;
    }
    q->webm_written += (uint64_t)q->webm_wbuf_len;
    q->webm_wbuf_len = 0;
    return true;
}

static void webm_pkt_sink(void *ctx, const uint8_t *data, size_t len)
{
    MacQtPlayer *q = ctx;
    if (!q || q->webm_disk_err || !data || len == 0)
        return;
    if (!q->webm_fref) {
        if (!open_webm_temp(q)) {
            q->webm_disk_err = true;
            return;
        }
    }
    if (q->webm_written + (uint64_t)q->webm_wbuf_len + (uint64_t)len > (uint64_t)QT_WEBM_SELF_MAX) {
        close_webm_temp(q, true);
        q->webm_disk_err = true;
        return;
    }
    while (len > 0) {
        size_t space = sizeof(q->webm_wbuf) - q->webm_wbuf_len;
        size_t take = len < space ? len : space;
        memcpy(q->webm_wbuf + q->webm_wbuf_len, data, take);
        q->webm_wbuf_len += take;
        data += take;
        len -= take;
        if (q->webm_wbuf_len == sizeof(q->webm_wbuf)) {
            if (!flush_webm_wbuf(q))
                return;
        }
    }
}

static void abort_save_mov(MacQtPlayer *q, bool delete_file)
{
    if (q->save_xfer) {
        au_http_cancel(q->save_xfer);
        q->save_xfer = NULL;
    }
    if (q->save_fref) {
        FSClose(q->save_fref);
        q->save_fref = 0;
    }
    if (delete_file && q->saving)
        FSpDelete(&q->save_spec);
    q->saving = false;
    q->save_written = 0;
    q->save_total = 0;
    q->save_pending_next = false;
    q->save_pending_finish = false;
    q->save_pending_fail = false;
    q->save_err[0] = 0;
}

static void show_alert_err(const char *msg)
{
    Str255 pmsg;
    mac_pstr(msg ? msg : "Could not save QuickTime movie.", pmsg);
    ParamText(pmsg, (ConstStringPtr) "\p", (ConstStringPtr) "\p", (ConstStringPtr) "\p");
    InitCursor();
    StopAlert(132, NULL);
}

static void show_alert_note(const char *title, const char *body)
{
    Str255 pt, pb;
    mac_pstr(title ? title : "QuickTime Movie Saved", pt);
    mac_pstr(body ? body : "", pb);
    ParamText(pt, pb, (ConstStringPtr) "\p", (ConstStringPtr) "\p");
    InitCursor();
    NoteAlert(137, NULL);
}

static void direct_cleanup(MacQtPlayer *q, bool delete_file);

static void set_error(MacQtPlayer *q, const char *msg)
{
    if (q->xfer) {
        au_http_cancel(q->xfer);
        q->xfer = NULL;
    }
    direct_cleanup(q, true);
    close_webm_temp(q, true);
    q->pending_range = false;
    q->pending_open = false;
    q->pending_fail = false;
    q->state = QT_ERROR;
    set_counted(q, false);
    snprintf(q->status_msg, sizeof q->status_msg, "%s", msg ? msg : "Video playback failed");
    inval_clip(q);
}

static void set_status(MacQtPlayer *q, const char *msg)
{
    snprintf(q->status_msg, sizeof q->status_msg, "%s", msg ? msg : "");
    inval_clip(q);
}

/* ---- HTTP moov fetcher callbacks ---- */

static void start_http_fetch(MacQtPlayer *q, const char *url, int64_t range_start, int64_t range_end);

static void cb_response(void *ctx, AuHttpTransfer *t, const AuHttpResponse *r)
{
    MacQtPlayer *q = ctx;
    if (t != q->xfer)
        return;

    if (r->url && r->url[0]) {
        au_free(q->final_url);
        q->final_url = au_strndup(r->url, strlen(r->url));
    }

    if (q->final_url && !is_http_url(q->final_url)) {
        snprintf(q->status_msg, sizeof q->status_msg, "Video redirected to HTTPS (HTTP only)");
        q->pending_fail = true;
        au_http_cancel(t);
        q->xfer = NULL;
        return;
    }

    if (q->expect_range) {
        if (r->status == 416 && ((q->scan.dash_mode && q->scan.sample_count > 0) ||
                                 (q->scan.webm_mode && q->scan.sample_count > 0))) {
            au_http_cancel(t);
            q->xfer = NULL;
            if (au_mp4_scan_eof(&q->scan) == AU_MP4_HAVE_MOOV) {
                q->pending_open = true;
                return;
            }
            snprintf(q->status_msg, sizeof q->status_msg, "%s",
                     q->scan.error[0] ? q->scan.error : "Malformed media stream");
            q->pending_fail = true;
            return;
        }
        if (q->scan.webm_mode && q->webm_ranged && r->status == 200) {
            /* Server ignored Range: restart WebM scan sequentially from byte 0. */
            q->webm_ranged = false;
            q->webm_no_range = true;
            q->expect_range = false;
            au_mp4_scan_free(&q->scan);
            au_mp4_scan_init(&q->scan, 0);
            q->scan.webm_pkt_write = webm_pkt_sink;
            q->scan.webm_pkt_ctx = q;
            if (r->content_length > 0)
                q->scan.total_size = (uint64_t)r->content_length;
            q->webm_wbuf_len = 0;
            q->webm_disk_err = false;
            if (q->webm_fref) {
                SetFPos(q->webm_fref, fsFromStart, (long)AU_MP4_SELF_MOV_HDR_LEN);
                SetEOF(q->webm_fref, (long)AU_MP4_SELF_MOV_HDR_LEN);
                q->webm_written = 0;
            }
            return;
        }
        if (r->status != 206) {
            snprintf(q->status_msg, sizeof q->status_msg, "Server does not support HTTP Range (HTTP %d)", r->status);
            q->pending_fail = true;
            au_http_cancel(t);
            q->xfer = NULL;
            return;
        }
    } else {
        if (r->status < 200 || r->status >= 300) {
            snprintf(q->status_msg, sizeof q->status_msg, "Video request failed (HTTP %d)", r->status);
            q->pending_fail = true;
            au_http_cancel(t);
            q->xfer = NULL;
            return;
        }
        if (r->content_length > 0) {
            q->scan.total_size = (uint64_t)r->content_length;
            if (q->scan.total_size > (uint64_t)QT_WEBM_SELF_MAX) {
                q->scan.webm_pkt_write = NULL;
                q->scan.webm_pkt_ctx = NULL;
            }
        }
    }
}

static void cb_data(void *ctx, AuHttpTransfer *t, const void *data, size_t len)
{
    MacQtPlayer *q = ctx;
    if (t != q->xfer || q->pending_range || q->pending_open || q->pending_fail)
        return;

    AuMp4ScanStatus st = au_mp4_scan_feed(&q->scan, (const uint8_t *)data, len);
    if (st == AU_MP4_MORE) {
        if (q->scan.webm_mode) {
            /* Switch large WebM streams from un-ranged GET (throttled ~30 KB/s
             * on YouTube) to bounded 512 KB Range chunks (~3 MB/s!). */
            if (!q->webm_ranged && !q->webm_no_range && !q->expect_range && q->scan.total_size > 262144u &&
                q->scan.pos < q->scan.total_size) {
                au_http_cancel(t);
                q->xfer = NULL;
                q->webm_ranged = true;
                uint64_t off = q->scan.pos;
                uint64_t end = off + (uint64_t)QT_CHUNK_BYTES - 1u;
                if (end >= q->scan.total_size)
                    end = q->scan.total_size - 1u;
                q->pending_range = true;
                q->pending_range_off = off;
                q->pending_range_end = (int64_t)end;
                return;
            }
            /* Update WebM progress text every 64 KB so UI never looks stuck. */
            uint64_t kb = q->scan.pos / 1024u;
            if (kb >= q->webm_status_kb + 64u || q->webm_status_kb == 0) {
                q->webm_status_kb = kb;
                char msg[96];
                if (q->scan.total_size > 0)
                    snprintf(msg, sizeof msg, "Loading WebM Opus (%lu / %lu KB)...", (unsigned long)kb,
                             (unsigned long)(q->scan.total_size / 1024u));
                else
                    snprintf(msg, sizeof msg, "Loading WebM Opus (%lu KB)...", (unsigned long)kb);
                set_status(q, msg);
            }
        }
        return;
    }

    au_http_cancel(t);
    q->xfer = NULL;

    if (st == AU_MP4_NEED_RANGE) {
        int max_jumps = q->scan.dash_mode ? 512 : 4;
        if (q->range_jumps >= max_jumps) {
            snprintf(q->status_msg, sizeof q->status_msg, "Too many Range jumps searching for movie index");
            q->pending_fail = true;
            return;
        }
        q->range_jumps++;
        q->pending_range = true;
        q->pending_range_off = q->scan.next_offset;
        q->pending_range_end = -1;
    } else if (st == AU_MP4_HAVE_MOOV) {
        q->pending_open = true;
    } else {
        snprintf(q->status_msg, sizeof q->status_msg, "%s",
                 q->scan.error[0] ? q->scan.error : "Malformed MP4 stream");
        q->pending_fail = true;
    }
}

static void cb_done(void *ctx, AuHttpTransfer *t, AuNetError err)
{
    MacQtPlayer *q = ctx;
    if (t != q->xfer)
        return;
    q->xfer = NULL;

    if (q->pending_range || q->pending_open || q->pending_fail)
        return;

    if (err == AU_NET_OK) {
        if (q->scan.webm_mode && q->webm_ranged && q->scan.total_size > 0 && q->scan.pos < q->scan.total_size &&
            q->scan.pos > q->webm_chunk_start) {
            uint64_t off = q->scan.pos;
            uint64_t end = off + (uint64_t)QT_CHUNK_BYTES - 1u;
            if (end >= q->scan.total_size)
                end = q->scan.total_size - 1u;
            q->pending_range = true;
            q->pending_range_off = off;
            q->pending_range_end = (int64_t)end;
            return;
        }
        AuMp4ScanStatus st = au_mp4_scan_eof(&q->scan);
        if (st == AU_MP4_HAVE_MOOV) {
            q->pending_open = true;
            return;
        }
        snprintf(q->status_msg, sizeof q->status_msg, "%s",
                 q->scan.error[0] ? q->scan.error : "Movie index not found");
        q->pending_fail = true;
        return;
    }

    snprintf(q->status_msg, sizeof q->status_msg, "Network error: %s", au_net_error_name(err));
    q->pending_fail = true;
}

static void start_http_fetch(MacQtPlayer *q, const char *url, int64_t range_start, int64_t range_end)
{
    AuNet *net = g_app ? au_app_net(g_app) : NULL;
    if (!net) {
        set_error(q, "Network stack is not available");
        return;
    }
    AuHttpRequest rq;
    au_http_request_init(&rq, url);
    rq.dest = AU_DEST_EMPTY;
    rq.mode = AU_MODE_NO_CORS;
    rq.no_cache = true;
    rq.allow_http_fallback = true;
    rq.range_start = range_start;
    rq.range_end = range_end;
    q->expect_range = (range_start >= 0);

    AuHttpCallbacks cb;
    memset(&cb, 0, sizeof cb);
    cb.ctx = q;
    cb.response = cb_response;
    cb.data = cb_data;
    cb.done = cb_done;

    q->xfer = au_http_start(net, &rq, &cb);
    au_http_request_free(&rq);
    if (!q->xfer)
        set_error(q, "Could not start HTTP video request");
}

/* ---- Write reference .mov and embed MovieController ---- */

static bool write_temp_mov_spec(const uint8_t *bytes, size_t len, FSSpec *out_spec, OSErr *out_err)
{
    short vref = 0;
    long dir = 0;
    OSErr err = FindFolder(-32768, 'temp', true, &vref, &dir);
    if (err != noErr)
        err = FindFolder(-32768, kDesktopFolderType, true, &vref, &dir);
    if (err != noErr) {
        *out_err = err;
        return false;
    }

    char cname[32];
    QT.seq++;
    snprintf(cname, sizeof cname, "MillaVid%lu.mov", (unsigned long)QT.seq);
    Str255 pname;
    mac_pstr(cname, pname);

    FSSpec spec;
    err = FSMakeFSSpec(vref, dir, pname, &spec);
    if (err == noErr)
        FSpDelete(&spec);
    else if (err != fnfErr) {
        *out_err = err;
        return false;
    }

    err = FSpCreate(&spec, 'TVOD', 'MooV', smSystemScript);
    if (err != noErr) {
        *out_err = err;
        return false;
    }
    short ref = 0;
    err = FSpOpenDF(&spec, fsRdWrPerm, &ref);
    if (err != noErr) {
        FSpDelete(&spec);
        *out_err = err;
        return false;
    }
    long count = (long)len;
    err = FSWrite(ref, &count, bytes);
    OSErr cerr = FSClose(ref);
    FlushVol(NULL, vref);
    if (err == noErr)
        err = cerr;
    if (err != noErr || (size_t)count != len) {
        FSpDelete(&spec);
        *out_err = err != noErr ? err : ioErr;
        return false;
    }

    *out_spec = spec;
    return true;
}

static bool write_temp_mov(MacQtPlayer *q, const uint8_t *bytes, size_t len, OSErr *out_err)
{
    if (!write_temp_mov_spec(bytes, len, &q->tmp_spec, out_err))
        return false;
    q->has_tmp_file = true;
    return true;
}

static bool finalize_self_mov_file(short fref, short vref, uint64_t media_bytes, const uint8_t *raw_moov,
                                   size_t raw_moov_len, OSErr *out_err)
{
    if (media_bytes == 0 || media_bytes > 0xFFFFFF00u) {
        if (out_err)
            *out_err = paramErr;
        return false;
    }
    size_t mlen = 0;
    AuMp4RefInfo info;
    uint8_t *self_moov = au_mp4_build_self_mov(raw_moov, raw_moov_len, AU_MP4_SELF_MOV_HDR_LEN, &mlen, &info);
    if (!self_moov || mlen == 0) {
        au_free(self_moov);
        if (out_err)
            *out_err = paramErr;
        return false;
    }
    OSErr err = SetFPos(fref, fsFromLEOF, 0);
    if (err == noErr) {
        long cnt = (long)mlen;
        err = FSWrite(fref, &cnt, self_moov);
        if (err == noErr && cnt != (long)mlen)
            err = ioErr;
    }
    au_free(self_moov);
    if (err == noErr) {
        uint8_t hdr[AU_MP4_SELF_MOV_HDR_LEN];
        au_mp4_write_self_mov_hdr(hdr, (uint32_t)media_bytes);
        err = SetFPos(fref, fsFromStart, 0);
        if (err == noErr) {
            long hcnt = (long)sizeof hdr;
            err = FSWrite(fref, &hcnt, hdr);
            if (err == noErr && hcnt != (long)sizeof hdr)
                err = ioErr;
        }
    }
    OSErr cerr = FSClose(fref);
    FlushVol(NULL, vref);
    if (err == noErr)
        err = cerr;
    if (out_err)
        *out_err = err;
    return err == noErr;
}

static void open_movie_from_moov(MacQtPlayer *q)
{
    const char *stream_url = (q->final_url && q->final_url[0]) ? q->final_url : q->url;
    if (!is_http_url(stream_url)) {
        close_webm_temp(q, true);
        set_error(q, "QuickTime streaming requires an http:// URL");
        return;
    }

    /* Retain raw moov bytes + total size so File > Save Page As can export a
     * self-contained offline QuickTime 6 .mov at any time during playback. */
    au_free(q->saved_moov);
    q->saved_moov = NULL;
    q->saved_moov_len = 0;
    q->saved_total_size = q->scan.total_size;
    if (q->scan.moov.data && q->scan.moov.len >= 8) {
        q->saved_moov = au_alloc(q->scan.moov.len);
        memcpy(q->saved_moov, q->scan.moov.data, q->scan.moov.len);
        q->saved_moov_len = q->scan.moov.len;
    }

    AuQtMovie movie = NULL;
    OSErr err_h = -1;
    OSErr err_f = -1;
    size_t dbg_len = 0;
    int dbg_dref = 1;

    /* Fast offline path for demuxed WebM Opus: flush pure Opus packets and
     * finish the contiguous self-contained .mov temp file (zero WebM gaps!). */
    if (q->scan.webm_mode && q->scan.webm_pkt_write) {
        if (q->webm_fref && flush_webm_wbuf(q) && q->webm_written > 0 && q->saved_moov) {
            short fref = q->webm_fref;
            uint64_t written = q->webm_written;
            q->webm_fref = 0;
            au_mp4_scan_free(&q->scan);
            OSErr ferr = noErr;
            if (finalize_self_mov_file(fref, q->tmp_spec.vRefNum, written, q->saved_moov, q->saved_moov_len, &ferr)) {
                q->tmp_is_self_mov = true;
                dbg_len = (size_t)written;
                short mref = 0;
                err_f = QT.OpenMovieFile(&q->tmp_spec, &mref, fsRdPerm);
                if (err_f == noErr) {
                    short res_id = kAuQtMovieInDataForkResID;
                    Boolean changed = false;
                    err_f = QT.NewMovieFromFile(&movie, mref, &res_id, NULL, (short)kAuQtNewMovieActive, &changed);
                    QT.CloseMovieFile(mref);
                    if (err_f != noErr)
                        movie = NULL;
                }
            } else {
                err_f = ferr;
                close_webm_temp(q, true);
            }
        } else {
            au_mp4_scan_free(&q->scan);
            close_webm_temp(q, true);
            set_error(q, "Could not buffer WebM Opus audio to temp file");
            return;
        }
    } else {
        close_webm_temp(q, true);
        size_t ref_len = 0;
        AuMp4RefInfo info;
        uint8_t *ref = au_mp4_build_ref_mov((const uint8_t *)q->scan.moov.data, q->scan.moov.len, stream_url, &ref_len,
                                            &info);
        au_mp4_scan_free(&q->scan);
        if (!ref || ref_len == 0) {
            au_free(ref);
            set_error(q, "Could not build QuickTime reference movie");
            return;
        }
        if (info.dref_count == 0) {
            au_free(ref);
            set_error(q, "MP4 has no data reference ('dref') for streaming");
            return;
        }
        dbg_len = ref_len;
        dbg_dref = info.dref_count;

        short flags = (short)(kAuQtNewMovieActive | kAuQtNewMovieAsyncOK);
        Boolean changed = false;

        /* 1. Try NewMovieFromHandle first: feeds the rewritten 'moov' directly
         *    in memory with newMovieAsyncOK so URL data refs load asynchronously. */
        if (QT.NewMovieFromHandle) {
            OSErr herr = noErr;
            Handle h = TempNewHandle((Size)ref_len, &herr);
            if (!h || herr != noErr)
                h = NewHandle((Size)ref_len);
            if (h) {
                HLock(h);
                memcpy(*h, ref, ref_len);
                HUnlock(h);
                err_h = QT.NewMovieFromHandle(&movie, h, flags, &changed);
                DisposeHandle(h);
                if (err_h != noErr)
                    movie = NULL;
            }
        }

        /* 2. Fall back to writing a temp .mov and opening via OpenMovieFile +
         *    NewMovieFromFile with movieInDataForkResID (-1) and newMovieAsyncOK. */
        if (!movie) {
            OSErr werr = noErr;
            if (write_temp_mov(q, ref, ref_len, &werr)) {
                short mref = 0;
                err_f = QT.OpenMovieFile(&q->tmp_spec, &mref, fsRdPerm);
                if (err_f == noErr) {
                    short res_id = kAuQtMovieInDataForkResID;
                    changed = false;
                    err_f = QT.NewMovieFromFile(&movie, mref, &res_id, NULL, flags, &changed);
                    QT.CloseMovieFile(mref);
                    if (err_f != noErr)
                        movie = NULL;
                }
            } else {
                err_f = werr;
            }
        }
        au_free(ref);
    }

    if (!movie) {
        char msg[128];
        snprintf(msg, sizeof msg, "QT open failed H=%d F=%d (qt=%08lx %luB d=%d)", (int)err_h, (int)err_f,
                 (unsigned long)QT.version, (unsigned long)dbg_len, dbg_dref);
        set_error(q, msg);
        return;
    }

    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)q->win);

    QT.SetMovieGWorld(movie, (CGrafPtr)q->win, NULL);
    compute_rects(q);
    Rect bounds = to_qd_rect(q->win_rect);
    AuQtMC mc = QT.NewMovieController(movie, &bounds, kAuQtMcTopLeftMovie | kAuQtMcScaleMovieToFit);
    if (!mc) {
        QT.DisposeMovie(movie);
        SetPort(saved);
        set_error(q, "QuickTime could not create MovieController");
        return;
    }

    q->movie = movie;
    q->mc = mc;
    q->auto_started = false;
    q->state = QT_PLAYING;
    q->status_msg[0] = 0;
    set_counted(q, true);

    apply_mc_geometry(q, true);
    if (QT.MCDoAction && (!QT.GetMovieLoadState || QT.GetMovieLoadState(q->movie) >= kAuQtLoadStatePlayable)) {
        QT.MCDoAction(q->mc, kAuQtMcActionPlay, (void *)0x00010000L);
        q->auto_started = true;
    }
    if (q->mc_visible)
        QT.MCDraw(q->mc, q->win);
    SetPort(saved);
}

/* ---- HLS (.m3u8) live & VOD multi-segment playback ---- */

static void hls_cleanup(MacQtPlayer *q)
{
    if (q->hls_xfer) {
        au_http_cancel(q->hls_xfer);
        q->hls_xfer = NULL;
    }
    if (q->hls_next_movie) {
        GrafPtr saved;
        GetPort(&saved);
        SetPort((GrafPtr)q->win);
        QT.DisposeMovie(q->hls_next_movie);
        q->hls_next_movie = NULL;
        SetPort(saved);
    }
    if (q->hls_has_next_file) {
        FSpDelete(&q->hls_next_spec);
        q->hls_has_next_file = false;
    }
    au_buf_free(&q->hls_buf);
    au_free(q->hls_xfer_final_url);
    q->hls_xfer_final_url = NULL;
    au_free(q->hls_media_url);
    q->hls_media_url = NULL;
    au_hls_playlist_free(&q->hls_pl);
    q->hls_mode = false;
    q->hls_is_vod = false;
    q->hls_target_dur_s = 6;
    q->hls_next_idx = 0;
    q->hls_last_seq = 0;
    q->hls_have_seq = false;
    q->hls_refresh_tick = 0;
    q->hls_fetching_pl = false;
    q->hls_pending_pl_done = false;
    q->hls_pending_seg_done = false;
    q->hls_pending_err = false;
    q->hls_err[0] = 0;
}

static void hls_cb_response(void *ctx, AuHttpTransfer *t, const AuHttpResponse *r)
{
    MacQtPlayer *q = ctx;
    if (!q || !q->hls_mode || t != q->hls_xfer)
        return;
    if (r->url && r->url[0]) {
        au_free(q->hls_xfer_final_url);
        q->hls_xfer_final_url = au_strndup(r->url, strlen(r->url));
    }
    if (r->status < 200 || r->status >= 300) {
        snprintf(q->hls_err, sizeof q->hls_err, "HLS HTTP error %d", r->status);
        q->hls_pending_err = true;
        q->hls_xfer = NULL;
        au_http_cancel(t);
    }
}

static void hls_cb_data(void *ctx, AuHttpTransfer *t, const void *data, size_t len)
{
    MacQtPlayer *q = ctx;
    if (!q || !q->hls_mode || t != q->hls_xfer || q->hls_pending_err || len == 0)
        return;
    size_t cap = q->hls_fetching_pl ? (512u * 1024u) : (4u * 1024u * 1024u);
    if (q->hls_buf.len + len > cap) {
        snprintf(q->hls_err, sizeof q->hls_err, "HLS %s too large for RAM", q->hls_fetching_pl ? "playlist" : "segment");
        q->hls_pending_err = true;
        q->hls_xfer = NULL;
        au_http_cancel(t);
        return;
    }
    au_buf_append(&q->hls_buf, data, len);
}

static void hls_cb_done(void *ctx, AuHttpTransfer *t, AuNetError err)
{
    MacQtPlayer *q = ctx;
    if (!q || t != q->hls_xfer)
        return;
    q->hls_xfer = NULL;
    if (!q->hls_mode || q->hls_pending_err)
        return;
    if (err != AU_NET_OK) {
        snprintf(q->hls_err, sizeof q->hls_err, "HLS network error: %s", au_net_error_name(err));
        q->hls_pending_err = true;
        return;
    }
    if (q->hls_fetching_pl)
        q->hls_pending_pl_done = true;
    else
        q->hls_pending_seg_done = true;
}

static void hls_start_fetch(MacQtPlayer *q, const char *url, bool is_pl)
{
    AuNet *net = g_app ? au_app_net(g_app) : NULL;
    if (!net) {
        set_error(q, "Network stack is not available");
        return;
    }
    if (q->hls_xfer) {
        au_http_cancel(q->hls_xfer);
        q->hls_xfer = NULL;
    }
    au_buf_free(&q->hls_buf);
    au_buf_init(&q->hls_buf);
    au_free(q->hls_xfer_final_url);
    q->hls_xfer_final_url = au_strndup(url, strlen(url));
    q->hls_fetching_pl = is_pl;
    q->hls_pending_pl_done = false;
    q->hls_pending_seg_done = false;
    q->hls_pending_err = false;
    q->hls_err[0] = 0;

    AuHttpRequest rq;
    au_http_request_init(&rq, url);
    rq.dest = AU_DEST_EMPTY;
    rq.mode = AU_MODE_NO_CORS;
    rq.no_cache = true;
    rq.allow_http_fallback = true;

    AuHttpCallbacks cb;
    memset(&cb, 0, sizeof cb);
    cb.ctx = q;
    cb.response = hls_cb_response;
    cb.data = hls_cb_data;
    cb.done = hls_cb_done;

    q->hls_xfer = au_http_start(net, &rq, &cb);
    au_http_request_free(&rq);
    if (!q->hls_xfer && !q->movie)
        set_error(q, "Could not start HLS request");
}

static bool hls_attach_movie(MacQtPlayer *q, AuQtMovie movie, const FSSpec *spec)
{
    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)q->win);

    if (q->movie && QT.StopMovie)
        QT.StopMovie(q->movie);
    if (q->mc) {
        QT.DisposeMovieController(q->mc);
        q->mc = NULL;
    }
    if (q->movie) {
        QT.DisposeMovie(q->movie);
        q->movie = NULL;
    }
    if (q->has_tmp_file) {
        FSpDelete(&q->tmp_spec);
        q->has_tmp_file = false;
    }

    q->tmp_spec = *spec;
    q->has_tmp_file = true;
    q->tmp_is_self_mov = true;

    QT.SetMovieGWorld(movie, (CGrafPtr)q->win, NULL);
    compute_rects(q);
    Rect bounds = to_qd_rect(q->win_rect);
    AuQtMC mc = QT.NewMovieController(movie, &bounds, kAuQtMcTopLeftMovie | kAuQtMcScaleMovieToFit);
    if (!mc) {
        QT.DisposeMovie(movie);
        SetPort(saved);
        return false;
    }

    q->movie = movie;
    q->mc = mc;
    q->state = QT_PLAYING;
    q->status_msg[0] = 0;
    set_counted(q, true);
    apply_mc_geometry(q, true);
    if (QT.MCDoAction) {
        QT.MCDoAction(q->mc, kAuQtMcActionPlay, (void *)0x00010000L);
        q->auto_started = true;
    }
    if (q->mc_visible)
        QT.MCDraw(q->mc, q->win);
    SetPort(saved);
    return true;
}

static void hls_maybe_fetch_next(MacQtPlayer *q)
{
    if (!q->hls_mode || q->hls_xfer || q->hls_next_movie)
        return;
    if (q->hls_next_idx < q->hls_pl.nsegs) {
        const AuHlsSeg *seg = &q->hls_pl.segs[q->hls_next_idx++];
        q->hls_last_seq = seg->seq;
        q->hls_have_seq = true;
        if (!q->movie)
            set_status(q, "Loading HLS segment...");
        hls_start_fetch(q, seg->url, false);
        return;
    }
    if (!q->hls_is_vod && q->hls_media_url && TickCount() >= q->hls_refresh_tick) {
        hls_start_fetch(q, q->hls_media_url, true);
    }
}

static void hls_handle_pl_done(MacQtPlayer *q)
{
    const char *base = (q->hls_xfer_final_url && q->hls_xfer_final_url[0]) ? q->hls_xfer_final_url : q->url;
    AuHlsPlaylist pl;
    bool ok = au_hls_parse_playlist(q->hls_buf.data ? q->hls_buf.data : "", q->hls_buf.len, base, &pl);
    au_buf_free(&q->hls_buf);
    au_buf_init(&q->hls_buf);

    if (!ok) {
        if (!q->movie)
            set_error(q, "Could not parse HLS playlist");
        else
            q->hls_refresh_tick = TickCount() + 180ul;
        return;
    }
    if (pl.encrypted) {
        au_hls_playlist_free(&pl);
        set_error(q, "HLS stream is encrypted (DRM not supported)");
        return;
    }
    if (pl.is_master && pl.best_variant_url) {
        char *vurl = au_strndup(pl.best_variant_url, strlen(pl.best_variant_url));
        au_hls_playlist_free(&pl);
        if (!q->movie)
            set_status(q, "Selecting Mac OS 9 HLS stream...");
        hls_start_fetch(q, vurl, true);
        au_free(vurl);
        return;
    }

    au_free(q->hls_media_url);
    q->hls_media_url = au_strndup(base, strlen(base));
    q->hls_is_vod = pl.is_vod;
    q->hls_target_dur_s = pl.target_dur_s ? pl.target_dur_s : 6;
    au_hls_playlist_free(&q->hls_pl);
    q->hls_pl = pl;

    if (!q->hls_have_seq) {
        if (q->hls_is_vod)
            q->hls_next_idx = 0;
        else
            q->hls_next_idx = q->hls_pl.nsegs > 2 ? (q->hls_pl.nsegs - 2) : 0;
    } else {
        int idx = q->hls_pl.nsegs;
        for (int i = 0; i < q->hls_pl.nsegs; i++) {
            if (q->hls_pl.segs[i].seq > q->hls_last_seq) {
                idx = i;
                break;
            }
        }
        q->hls_next_idx = idx;
    }
    unsigned long wait_s = q->hls_target_dur_s > 2 ? (q->hls_target_dur_s / 2u) : 2u;
    q->hls_refresh_tick = TickCount() + wait_s * 60ul;
    hls_maybe_fetch_next(q);
}

static void hls_handle_seg_done(MacQtPlayer *q)
{
    size_t mov_len = 0;
    AuTsMovInfo info;
    uint8_t *mov = au_ts_to_mov((const uint8_t *)q->hls_buf.data, q->hls_buf.len, &mov_len, &info);
    au_buf_free(&q->hls_buf);
    au_buf_init(&q->hls_buf);

    if (!mov || mov_len == 0) {
        au_free(mov);
        if (!q->movie)
            set_error(q, "HLS segment has no H.264/AAC TS tracks");
        else
            hls_maybe_fetch_next(q);
        return;
    }

    FSSpec spec;
    OSErr werr = noErr;
    bool wrote = write_temp_mov_spec(mov, mov_len, &spec, &werr);
    au_free(mov);
    if (!wrote) {
        if (!q->movie) {
            char msg[96];
            snprintf(msg, sizeof msg, "Could not write HLS temp movie (err %d)", (int)werr);
            set_error(q, msg);
        }
        return;
    }

    AuQtMovie movie = NULL;
    short mref = 0;
    OSErr err = QT.OpenMovieFile(&spec, &mref, fsRdPerm);
    if (err == noErr) {
        short res_id = kAuQtMovieInDataForkResID;
        Boolean changed = false;
        err = QT.NewMovieFromFile(&movie, mref, &res_id, NULL, (short)kAuQtNewMovieActive, &changed);
        QT.CloseMovieFile(mref);
        if (err != noErr)
            movie = NULL;
    }
    if (!movie) {
        FSpDelete(&spec);
        if (!q->movie) {
            char msg[96];
            snprintf(msg, sizeof msg, "QuickTime could not open HLS segment (err %d)", (int)err);
            set_error(q, msg);
        } else {
            hls_maybe_fetch_next(q);
        }
        return;
    }

    if (!q->movie) {
        if (!hls_attach_movie(q, movie, &spec)) {
            FSpDelete(&spec);
            set_error(q, "QuickTime could not create MovieController");
            return;
        }
        hls_maybe_fetch_next(q);
    } else {
        if (q->hls_next_movie) {
            QT.DisposeMovie(q->hls_next_movie);
            q->hls_next_movie = NULL;
        }
        if (q->hls_has_next_file) {
            FSpDelete(&q->hls_next_spec);
            q->hls_has_next_file = false;
        }
        q->hls_next_movie = movie;
        q->hls_next_spec = spec;
        q->hls_has_next_file = true;
    }
}

/* ---- Direct HTTP/HTTPS temp-file audio/media playback (MP3/WAV/AIFF/M4A) ---- */

static void direct_cleanup(MacQtPlayer *q, bool delete_file)
{
    if (q->direct_fref) {
        FSClose(q->direct_fref);
        q->direct_fref = 0;
    }
    if (delete_file && q->has_tmp_file) {
        FSpDelete(&q->tmp_spec);
        q->has_tmp_file = false;
        q->tmp_is_self_mov = false;
    }
    q->direct_mode = false;
    q->direct_written = 0;
    q->direct_total = 0;
    q->direct_status_kb = 0;
    q->direct_mime[0] = 0;
    q->direct_pending_open = false;
    q->direct_pending_fail = false;
    q->direct_err[0] = 0;
}

static void direct_pick_type(const MacQtPlayer *q, const uint8_t *first, size_t len, const char **out_ext,
                             OSType *out_type)
{
    const char *m = q->direct_mime;
    const char *u = (q->final_url && q->final_url[0]) ? q->final_url : q->url;

    if (mime_starts_with(m, "audio/wav") || mime_starts_with(m, "audio/x-wav") || mime_starts_with(m, "audio/wave") ||
        url_has_ci_suffix(u, ".wav") || (first && len >= 4 && memcmp(first, "RIFF", 4) == 0)) {
        *out_ext = ".wav";
        *out_type = 'WAVE';
        return;
    }
    if (mime_starts_with(m, "audio/aiff") || mime_starts_with(m, "audio/x-aiff") || url_has_ci_suffix(u, ".aif") ||
        url_has_ci_suffix(u, ".aiff") || (first && len >= 4 && memcmp(first, "FORM", 4) == 0)) {
        *out_ext = ".aif";
        *out_type = 'AIFF';
        return;
    }
    if (mime_starts_with(m, "audio/mp4") || mime_starts_with(m, "audio/x-m4a") || mime_starts_with(m, "audio/aac") ||
        url_has_ci_suffix(u, ".m4a")) {
        *out_ext = ".m4a";
        *out_type = 'MooV';
        return;
    }
    if (mime_starts_with(m, "video/mp4") || mime_starts_with(m, "video/x-m4v") ||
        mime_starts_with(m, "video/quicktime") || url_has_ci_suffix(u, ".mp4") || url_has_ci_suffix(u, ".mov") ||
        (first && len >= 8 && memcmp(first + 4, "ftyp", 4) == 0)) {
        *out_ext = ".mp4";
        *out_type = 'MooV';
        return;
    }
    /* Default: MP3 (covers audio/mpeg, audio/mp3, Spotify p.scdn.co/mp3-preview/*,
     * ID3-tagged streams, and raw MPEG Layer 3 sync frames). */
    *out_ext = ".mp3";
    *out_type = 'Mp3 ';
}

static bool direct_open_temp(MacQtPlayer *q, const uint8_t *first, size_t len)
{
    short vref = 0;
    long dir = 0;
    OSErr err = FindFolder(-32768, 'temp', true, &vref, &dir);
    if (err != noErr)
        err = FindFolder(-32768, kDesktopFolderType, true, &vref, &dir);
    if (err != noErr)
        return false;

    const char *ext = ".mp3";
    OSType ftype = 'Mp3 ';
    direct_pick_type(q, first, len, &ext, &ftype);

    char cname[32];
    QT.seq++;
    snprintf(cname, sizeof cname, "MillaAud%lu%s", (unsigned long)QT.seq, ext);
    Str255 pname;
    mac_pstr(cname, pname);

    FSSpec spec;
    err = FSMakeFSSpec(vref, dir, pname, &spec);
    if (err == noErr)
        FSpDelete(&spec);
    else if (err != fnfErr)
        return false;

    if (FSpCreate(&spec, 'TVOD', ftype, smSystemScript) != noErr)
        return false;
    short ref = 0;
    if (FSpOpenDF(&spec, fsRdWrPerm, &ref) != noErr) {
        FSpDelete(&spec);
        return false;
    }
    q->tmp_spec = spec;
    q->has_tmp_file = true;
    q->tmp_is_self_mov = false;
    q->direct_fref = ref;
    return true;
}

static void direct_cb_response(void *ctx, AuHttpTransfer *t, const AuHttpResponse *r)
{
    MacQtPlayer *q = ctx;
    if (!q || !q->direct_mode || t != q->xfer)
        return;
    if (r->url && r->url[0]) {
        au_free(q->final_url);
        q->final_url = au_strndup(r->url, strlen(r->url));
    }
    if (r->status < 200 || r->status >= 300) {
        snprintf(q->direct_err, sizeof q->direct_err, "Audio HTTP error %d", r->status);
        q->direct_pending_fail = true;
        q->xfer = NULL;
        au_http_cancel(t);
        return;
    }
    if (r->mime && r->mime[0]) {
        snprintf(q->direct_mime, sizeof q->direct_mime, "%s", r->mime);
        if (mime_starts_with(r->mime, "text/") || mime_starts_with(r->mime, "application/json") ||
            mime_starts_with(r->mime, "application/xml") || mime_starts_with(r->mime, "application/javascript")) {
            snprintf(q->direct_err, sizeof q->direct_err, "Unsupported media response (%s)", r->mime);
            q->direct_pending_fail = true;
            q->xfer = NULL;
            au_http_cancel(t);
            return;
        }
    }
    if (r->content_length > 0) {
        if ((uint64_t)r->content_length > (uint64_t)QT_DIRECT_MAX) {
            snprintf(q->direct_err, sizeof q->direct_err, "Media too large for QuickTime buffer (>16 MB)");
            q->direct_pending_fail = true;
            q->xfer = NULL;
            au_http_cancel(t);
            return;
        }
        q->direct_total = (uint64_t)r->content_length;
    }
}

static void direct_cb_data(void *ctx, AuHttpTransfer *t, const void *data, size_t len)
{
    MacQtPlayer *q = ctx;
    if (!q || !q->direct_mode || t != q->xfer || q->direct_pending_fail || len == 0)
        return;
    if (q->direct_written + (uint64_t)len > (uint64_t)QT_DIRECT_MAX) {
        snprintf(q->direct_err, sizeof q->direct_err, "Media exceeded 16 MB QuickTime buffer");
        q->direct_pending_fail = true;
        q->xfer = NULL;
        au_http_cancel(t);
        return;
    }
    if (!q->direct_fref) {
        if (!direct_open_temp(q, (const uint8_t *)data, len)) {
            snprintf(q->direct_err, sizeof q->direct_err, "Could not create temp audio file");
            q->direct_pending_fail = true;
            q->xfer = NULL;
            au_http_cancel(t);
            return;
        }
    }
    long cnt = (long)len;
    OSErr err = FSWrite(q->direct_fref, &cnt, data);
    if (err != noErr || cnt != (long)len) {
        snprintf(q->direct_err, sizeof q->direct_err, "Disk write error (%d) buffering audio", (int)err);
        q->direct_pending_fail = true;
        q->xfer = NULL;
        au_http_cancel(t);
        return;
    }
    q->direct_written += (uint64_t)len;
    uint64_t kb = q->direct_written / 1024u;
    if (kb >= q->direct_status_kb + 64u) {
        q->direct_status_kb = kb;
        char msg[96];
        if (q->direct_total > 0)
            snprintf(msg, sizeof msg, "Loading audio (%lu / %lu KB)...", (unsigned long)kb,
                     (unsigned long)(q->direct_total / 1024u));
        else
            snprintf(msg, sizeof msg, "Loading audio (%lu KB)...", (unsigned long)kb);
        set_status(q, msg);
    }
}

static void direct_cb_done(void *ctx, AuHttpTransfer *t, AuNetError err)
{
    MacQtPlayer *q = ctx;
    if (!q || t != q->xfer)
        return;
    q->xfer = NULL;
    if (!q->direct_mode || q->direct_pending_fail)
        return;
    if (err != AU_NET_OK) {
        snprintf(q->direct_err, sizeof q->direct_err, "Audio network error: %s", au_net_error_name(err));
        q->direct_pending_fail = true;
        return;
    }
    if (q->direct_written == 0 || !q->direct_fref) {
        snprintf(q->direct_err, sizeof q->direct_err, "Empty audio stream");
        q->direct_pending_fail = true;
        return;
    }
    q->direct_pending_open = true;
}

static void direct_start_fetch(MacQtPlayer *q, const char *url)
{
    AuNet *net = g_app ? au_app_net(g_app) : NULL;
    if (!net) {
        set_error(q, "Network stack is not available");
        return;
    }
    AuHttpRequest rq;
    au_http_request_init(&rq, url);
    rq.dest = AU_DEST_EMPTY;
    rq.mode = AU_MODE_NO_CORS;
    rq.no_cache = true;
    rq.allow_http_fallback = true;

    AuHttpCallbacks cb;
    memset(&cb, 0, sizeof cb);
    cb.ctx = q;
    cb.response = direct_cb_response;
    cb.data = direct_cb_data;
    cb.done = direct_cb_done;

    q->xfer = au_http_start(net, &rq, &cb);
    au_http_request_free(&rq);
    if (!q->xfer)
        set_error(q, "Could not start audio download");
}

static void direct_open_movie(MacQtPlayer *q)
{
    if (q->direct_fref) {
        FSClose(q->direct_fref);
        q->direct_fref = 0;
        FlushVol(NULL, q->tmp_spec.vRefNum);
    }
    if (!q->has_tmp_file || q->direct_written == 0) {
        set_error(q, "No audio data received");
        return;
    }

    AuQtMovie movie = NULL;
    short mref = 0;
    OSErr err = QT.OpenMovieFile(&q->tmp_spec, &mref, fsRdPerm);
    if (err == noErr) {
        /* Try res_id = 0 first so QuickTime 6's native MP3/WAV/AIFF Movie Importer
         * handles raw audio files, then fall back to data-fork movie (-1) for MP4/M4A. */
        short res_id = 0;
        Boolean changed = false;
        err = QT.NewMovieFromFile(&movie, mref, &res_id, NULL, (short)kAuQtNewMovieActive, &changed);
        if (err != noErr || !movie) {
            movie = NULL;
            res_id = kAuQtMovieInDataForkResID;
            changed = false;
            err = QT.NewMovieFromFile(&movie, mref, &res_id, NULL, (short)kAuQtNewMovieActive, &changed);
            if (err != noErr)
                movie = NULL;
        }
        QT.CloseMovieFile(mref);
    }

    if (!movie) {
        char msg[128];
        snprintf(msg, sizeof msg, "QuickTime could not open audio (err %d, %lu KB)", (int)err,
                 (unsigned long)(q->direct_written / 1024u));
        set_error(q, msg);
        return;
    }

    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)q->win);

    QT.SetMovieGWorld(movie, (CGrafPtr)q->win, NULL);
    compute_rects(q);
    Rect bounds = to_qd_rect(q->win_rect);
    AuQtMC mc = QT.NewMovieController(movie, &bounds, kAuQtMcTopLeftMovie | kAuQtMcScaleMovieToFit);
    if (!mc) {
        QT.DisposeMovie(movie);
        SetPort(saved);
        set_error(q, "QuickTime could not create MovieController");
        return;
    }

    q->movie = movie;
    q->mc = mc;
    q->auto_started = false;
    q->state = QT_PLAYING;
    q->status_msg[0] = 0;
    set_counted(q, true);

    apply_mc_geometry(q, true);
    if (QT.MCDoAction) {
        QT.MCDoAction(q->mc, kAuQtMcActionPlay, (void *)0x00010000L);
        q->auto_started = true;
    }
    if (q->mc_visible)
        QT.MCDraw(q->mc, q->win);
    SetPort(saved);
}

/* ---- Public API ---- */

MacQtPlayer *mac_qt_new(WindowPtr win)
{
    MacQtPlayer *q = au_calloc(sizeof *q);
    q->win = win;
    return q;
}

void mac_qt_stop(MacQtPlayer *q)
{
    if (!q)
        return;
    AuIRect old_clip = q->clip_rect;
    abort_save_mov(q, true);
    hls_cleanup(q);
    if (q->xfer) {
        au_http_cancel(q->xfer);
        q->xfer = NULL;
    }
    au_mp4_scan_free(&q->scan);
    au_free(q->url);
    q->url = NULL;
    au_free(q->final_url);
    q->final_url = NULL;
    au_free(q->saved_moov);
    q->saved_moov = NULL;
    q->saved_moov_len = 0;
    q->saved_total_size = 0;

    if (q->mc || q->movie) {
        GrafPtr saved;
        GetPort(&saved);
        SetPort((GrafPtr)q->win);
        if (q->movie && QT.StopMovie)
            QT.StopMovie(q->movie);
        if (q->mc) {
            QT.DisposeMovieController(q->mc);
            q->mc = NULL;
        }
        if (q->movie) {
            QT.DisposeMovie(q->movie);
            q->movie = NULL;
        }
        SetPort(saved);
    }
    close_webm_temp(q, true);
    direct_cleanup(q, true);

    q->state = QT_IDLE;
    q->pending_range = false;
    q->pending_range_end = -1;
    q->pending_open = false;
    q->pending_fail = false;
    q->webm_ranged = false;
    q->webm_no_range = false;
    q->webm_chunk_start = 0;
    q->webm_status_kb = 0;
    q->mc_visible = false;
    q->clip_rect = (AuIRect){0, 0, 0, 0};
    q->win_rect = (AuIRect){0, 0, 0, 0};
    q->applied_win = (AuIRect){0, 0, 0, 0};
    q->applied_clip = (AuIRect){0, 0, 0, 0};
    q->status_msg[0] = 0;
    set_counted(q, false);

    if (q->win && !au_irect_empty(old_clip)) {
        GrafPtr saved;
        GetPort(&saved);
        SetPort((GrafPtr)q->win);
        Rect r = to_qd_rect(old_clip);
        InvalRect(&r);
        SetPort(saved);
    }
}

void mac_qt_free(MacQtPlayer *q)
{
    if (!q)
        return;
    mac_qt_stop(q);
    au_free(q);
}

bool mac_qt_play(MacQtPlayer *q, const char *url, AuIRect doc_rect, AuIRect page_rect, int scroll_x, int scroll_y)
{
    if (!q || !url || !url[0])
        return false;
    /* Deduplicate repeated JS video.play() calls for the same active stream. */
    if ((q->state == QT_FETCHING || q->state == QT_PLAYING) && q->url && strcmp(q->url, url) == 0) {
        q->doc_rect = doc_rect;
        q->page_rect = page_rect;
        q->scroll_x = scroll_x;
        q->scroll_y = scroll_y;
        compute_rects(q);
        if (q->state == QT_PLAYING)
            apply_mc_geometry(q, false);
        else
            inval_clip(q);
        return true;
    }
    mac_qt_stop(q);

    q->doc_rect = doc_rect;
    q->page_rect = page_rect;
    q->scroll_x = scroll_x;
    q->scroll_y = scroll_y;
    compute_rects(q);

    if (!QT.ok) {
        set_error(q, "QuickTime is not installed on this Mac");
        return false;
    }
    bool is_hls = au_hls_is_playlist(NULL, url);
    if (is_hls) {
        if (!is_http_or_https_url(url)) {
            set_error(q, "HLS streaming requires an http:// or https:// URL");
            return false;
        }
        q->url = au_strndup(url, strlen(url));
        q->final_url = au_strndup(url, strlen(url));
        q->hls_mode = true;
        q->hls_target_dur_s = 6;
        q->state = QT_FETCHING;
        set_counted(q, true);
        set_status(q, "Loading HLS playlist...");
        hls_start_fetch(q, q->url, true);
        return true;
    }
    /* Only use temp-file direct_mode for MP3/WAV/AIFF/Spotify previews or HTTPS
     * fallback (when Recordilla is not installed). Never let compact <audio>
     * geometry hijack HTTP M4A/MP4 streams away from moov-only streaming. */
    if (is_direct_audio_url(url) || !is_http_url(url)) {
        if (!is_http_or_https_url(url)) {
            set_error(q, "QuickTime playback requires an http:// or https:// URL");
            return false;
        }
        q->url = au_strndup(url, strlen(url));
        q->final_url = au_strndup(url, strlen(url));
        q->direct_mode = true;
        q->state = QT_FETCHING;
        set_counted(q, true);
        set_status(q, "Loading audio...");
        direct_start_fetch(q, q->url);
        return true;
    }

    q->url = au_strndup(url, strlen(url));
    q->final_url = au_strndup(url, strlen(url));
    q->range_jumps = 0;
    q->pending_range_end = -1;
    q->webm_ranged = false;
    q->webm_no_range = false;
    q->webm_chunk_start = 0;
    q->webm_status_kb = 0;
    q->state = QT_FETCHING;
    set_counted(q, true);
    au_mp4_scan_init(&q->scan, 0);
    q->scan.webm_pkt_write = webm_pkt_sink;
    q->scan.webm_pkt_ctx = q;
    set_status(q, "Loading video index...");
    start_http_fetch(q, q->url, -1, -1);
    return true;
}

void mac_qt_layout(MacQtPlayer *q, AuIRect page_rect, int scroll_x, int scroll_y)
{
    if (!q || q->state == QT_IDLE)
        return;
    q->page_rect = page_rect;
    q->scroll_x = scroll_x;
    q->scroll_y = scroll_y;
    compute_rects(q);
    if (q->state == QT_PLAYING)
        apply_mc_geometry(q, false);
}

AuIRect mac_qt_visible_rect(const MacQtPlayer *q)
{
    if (!q || q->state == QT_IDLE)
        return (AuIRect){0, 0, 0, 0};
    return q->clip_rect;
}

bool mac_qt_is_active(const MacQtPlayer *q)
{
    return q && q->state != QT_IDLE;
}

/* ---- Async Save-as-.mov (offline self-contained QuickTime 6 .mov) ---- */

static void start_save_fetch(MacQtPlayer *q);

static void save_cb_response(void *ctx, AuHttpTransfer *t, const AuHttpResponse *r)
{
    MacQtPlayer *q = ctx;
    if (t != q->save_xfer)
        return;
    if (q->save_expect_range && r->status == 200) {
        /* Server ignored Range: restart full sequential write from byte 0. */
        q->save_no_range = true;
        q->save_expect_range = false;
        if (r->content_length > 0)
            q->save_total = (uint64_t)r->content_length;
        if (q->save_fref) {
            SetFPos(q->save_fref, fsFromStart, (long)AU_MP4_SELF_MOV_HDR_LEN);
            SetEOF(q->save_fref, (long)AU_MP4_SELF_MOV_HDR_LEN);
            q->save_written = 0;
        }
        return;
    }
    if (q->save_expect_range && r->status == 416 && q->save_written > 0) {
        au_http_cancel(t);
        q->save_xfer = NULL;
        q->save_pending_finish = true;
        return;
    }
    if (r->status < 200 || r->status >= 300) {
        snprintf(q->save_err, sizeof q->save_err, "Save failed (HTTP %d).", r->status);
        q->save_pending_fail = true;
        au_http_cancel(t);
        q->save_xfer = NULL;
        return;
    }
    if (!q->save_expect_range && r->content_length > 0)
        q->save_total = (uint64_t)r->content_length;
}

static void save_cb_data(void *ctx, AuHttpTransfer *t, const void *data, size_t len)
{
    MacQtPlayer *q = ctx;
    if (t != q->save_xfer || !q->save_fref || q->save_pending_fail || q->save_pending_finish)
        return;
    if (len == 0)
        return;
    long cnt = (long)len;
    OSErr err = FSWrite(q->save_fref, &cnt, data);
    if (err != noErr || cnt != (long)len) {
        snprintf(q->save_err, sizeof q->save_err, "Disk write error (%d) while saving .mov.", (int)err);
        q->save_pending_fail = true;
        au_http_cancel(t);
        q->save_xfer = NULL;
        return;
    }
    q->save_written += (uint64_t)len;
}

static void save_cb_done(void *ctx, AuHttpTransfer *t, AuNetError err)
{
    MacQtPlayer *q = ctx;
    if (t != q->save_xfer)
        return;
    q->save_xfer = NULL;
    if (q->save_pending_fail || q->save_pending_finish)
        return;
    if (err != AU_NET_OK) {
        snprintf(q->save_err, sizeof q->save_err, "Network error while saving .mov: %s", au_net_error_name(err));
        q->save_pending_fail = true;
        return;
    }
    if (!q->save_no_range && q->save_total > 0 && q->save_written < q->save_total &&
        q->save_written > q->save_chunk_start) {
        q->save_pending_next = true;
        return;
    }
    q->save_pending_finish = true;
}

static void start_save_fetch(MacQtPlayer *q)
{
    AuNet *net = g_app ? au_app_net(g_app) : NULL;
    const char *url = (q->final_url && q->final_url[0]) ? q->final_url : q->url;
    if (!net || !is_http_url(url)) {
        snprintf(q->save_err, sizeof q->save_err, "Stream URL is no longer available.");
        q->save_pending_fail = true;
        return;
    }
    AuHttpRequest rq;
    au_http_request_init(&rq, url);
    rq.dest = AU_DEST_EMPTY;
    rq.mode = AU_MODE_NO_CORS;
    rq.no_cache = true;
    rq.allow_http_fallback = true;
    if (!q->save_no_range && q->save_total > 0) {
        uint64_t off = q->save_written;
        uint64_t end = off + (uint64_t)QT_CHUNK_BYTES - 1u;
        if (end >= q->save_total)
            end = q->save_total - 1u;
        rq.range_start = (int64_t)off;
        rq.range_end = (int64_t)end;
        q->save_expect_range = true;
    } else {
        rq.range_start = -1;
        rq.range_end = -1;
        q->save_expect_range = false;
    }
    q->save_chunk_start = q->save_written;

    AuHttpCallbacks cb;
    memset(&cb, 0, sizeof cb);
    cb.ctx = q;
    cb.response = save_cb_response;
    cb.data = save_cb_data;
    cb.done = save_cb_done;

    q->save_xfer = au_http_start(net, &rq, &cb);
    au_http_request_free(&rq);
    if (!q->save_xfer) {
        snprintf(q->save_err, sizeof q->save_err, "Could not start HTTP request to save .mov.");
        q->save_pending_fail = true;
    }
}

bool mac_qt_can_save(const MacQtPlayer *q)
{
    return q && q->state == QT_PLAYING && q->saved_moov && q->saved_moov_len >= 8;
}

static void make_mov_filename(const char *suggested, char out[32])
{
    char stem[32];
    size_t slen = 0;
    if (suggested && suggested[0]) {
        /* Strip path/query and keep Mac HFS-safe ASCII characters. */
        const char *p = suggested;
        while (*p && *p != '?' && *p != '#' && slen < 27) {
            unsigned char c = (unsigned char)*p++;
            if (c == ':' || c == '/' || c == '\\' || c < 32)
                c = '_';
            stem[slen++] = (char)c;
        }
    }
    stem[slen] = 0;
    /* Strip common media/html extensions before appending .mov */
    static const char *const kExts[] = {".html", ".htm", ".mp4", ".m4a", ".m4v", ".webm", ".mov", ".txt"};
    for (size_t i = 0; i < sizeof(kExts) / sizeof(kExts[0]); i++) {
        size_t el = strlen(kExts[i]);
        if (slen > el && au_ieq(stem + slen - el, el, kExts[i], el)) {
            slen -= el;
            stem[slen] = 0;
            break;
        }
    }
    if (slen == 0) {
        memcpy(stem, "stream", 7);
        slen = 6;
    }
    if (slen > 27)
        slen = 27;
    memcpy(out, stem, slen);
    memcpy(out + slen, ".mov", 5);
}

static OSErr copy_fsspec(const FSSpec *src, const FSSpec *dst, uint64_t *out_bytes)
{
    short sref = 0, dref = 0;
    OSErr err = FSpOpenDF(src, fsRdPerm, &sref);
    if (err != noErr)
        return err;
    err = FSpDelete(dst);
    if (err != noErr && err != fnfErr) {
        FSClose(sref);
        return err;
    }
    err = FSpCreate(dst, 'TVOD', 'MooV', smSystemScript);
    if (err != noErr) {
        FSClose(sref);
        return err;
    }
    err = FSpOpenDF(dst, fsRdWrPerm, &dref);
    if (err != noErr) {
        FSClose(sref);
        FSpDelete(dst);
        return err;
    }
    uint8_t *buf = au_alloc(32768);
    uint64_t total = 0;
    for (;;) {
        long cnt = 32768;
        OSErr rerr = FSRead(sref, &cnt, buf);
        if (cnt > 0) {
            long wcnt = cnt;
            OSErr werr = FSWrite(dref, &wcnt, buf);
            if (werr != noErr || wcnt != cnt) {
                err = werr != noErr ? werr : ioErr;
                break;
            }
            total += (uint64_t)cnt;
        }
        if (rerr == eofErr) {
            err = noErr;
            break;
        }
        if (rerr != noErr) {
            err = rerr;
            break;
        }
    }
    au_free(buf);
    FSClose(sref);
    OSErr cerr = FSClose(dref);
    if (err == noErr)
        err = cerr;
    if (err == noErr)
        FlushVol(NULL, dst->vRefNum);
    else
        FSpDelete(dst);
    if (out_bytes)
        *out_bytes = total;
    return err;
}

void mac_qt_save_mov(MacQtPlayer *q, const char *suggested_name)
{
    if (!mac_qt_can_save(q))
        return;
    if (q->saving) {
        show_alert_note("Save Already In Progress", "Milla is already saving this QuickTime movie in the background.");
        return;
    }

    char mov_name[32];
    make_mov_filename(suggested_name, mov_name);
    Str255 pname;
    mac_pstr(mov_name, pname);

    StandardFileReply reply;
    memset(&reply, 0, sizeof reply);
    StandardPutFile((ConstStringPtr) "\pSave QuickTime Movie as:", pname, &reply);
    if (!reply.sfGood)
        return;

    /* Fast path: WebM Opus is already a complete offline self-contained .mov
     * on disk at q->tmp_spec — copy it directly with zero extra network wait. */
    if (q->tmp_is_self_mov && q->has_tmp_file) {
        uint64_t bytes = 0;
        OSErr err = copy_fsspec(&q->tmp_spec, &reply.sfFile, &bytes);
        if (err != noErr) {
            char msg[96];
            snprintf(msg, sizeof msg, "Could not save QuickTime movie (error %d).", (int)err);
            show_alert_err(msg);
        } else {
            char body[160];
            char fname[64];
            size_t fn = reply.sfFile.name[0];
            if (fn >= sizeof fname)
                fn = sizeof(fname) - 1;
            memcpy(fname, reply.sfFile.name + 1, fn);
            fname[fn] = 0;
            snprintf(body, sizeof body, "Saved \"%s\" (%lu KB). Double-click it to open offline in QuickTime Player 6.",
                     fname, (unsigned long)(bytes / 1024u));
            show_alert_note("QuickTime Movie Saved", body);
        }
        return;
    }

    /* Remote MP4 / DASH path: stream raw media bytes via bounded 512 KB Range
     * chunks into a self-contained QuickTime 6 .mov in the background. */
    OSErr err = FSpDelete(&reply.sfFile);
    if (err != noErr && err != fnfErr) {
        char msg[96];
        snprintf(msg, sizeof msg, "Could not overwrite destination file (error %d).", (int)err);
        show_alert_err(msg);
        return;
    }
    err = FSpCreate(&reply.sfFile, 'TVOD', 'MooV', smSystemScript);
    if (err != noErr) {
        char msg[96];
        snprintf(msg, sizeof msg, "Could not create QuickTime movie (error %d).", (int)err);
        show_alert_err(msg);
        return;
    }
    short fref = 0;
    err = FSpOpenDF(&reply.sfFile, fsRdWrPerm, &fref);
    if (err != noErr) {
        FSpDelete(&reply.sfFile);
        char msg[96];
        snprintf(msg, sizeof msg, "Could not open QuickTime movie for writing (error %d).", (int)err);
        show_alert_err(msg);
        return;
    }
    uint8_t hdr[AU_MP4_SELF_MOV_HDR_LEN];
    au_mp4_write_self_mov_hdr(hdr, 0);
    long hcnt = (long)sizeof hdr;
    err = FSWrite(fref, &hcnt, hdr);
    if (err != noErr || hcnt != (long)sizeof hdr) {
        FSClose(fref);
        FSpDelete(&reply.sfFile);
        show_alert_err("Could not write QuickTime movie header.");
        return;
    }

    q->saving = true;
    q->save_spec = reply.sfFile;
    q->save_fref = fref;
    q->save_written = 0;
    q->save_total = q->saved_total_size;
    q->save_no_range = false;
    q->save_pending_next = false;
    q->save_pending_finish = false;
    q->save_pending_fail = false;
    q->save_err[0] = 0;
    start_save_fetch(q);
}

void mac_qt_idle(MacQtPlayer *q)
{
    if (!q || q->state == QT_IDLE)
        return;

    /* Drive HLS (.m3u8) live & VOD segment state machine */
    if (q->hls_mode) {
        if (q->hls_pending_err) {
            q->hls_pending_err = false;
            if (!q->movie) {
                char msg[128];
                snprintf(msg, sizeof msg, "%s", q->hls_err[0] ? q->hls_err : "HLS stream error");
                set_error(q, msg);
                return;
            }
            /* Tolerate transient live segment/playlist hiccups while playing */
            q->hls_refresh_tick = TickCount() + 180ul;
        }
        if (q->hls_pending_pl_done) {
            q->hls_pending_pl_done = false;
            hls_handle_pl_done(q);
            return;
        }
        if (q->hls_pending_seg_done) {
            q->hls_pending_seg_done = false;
            hls_handle_seg_done(q);
            return;
        }
    }

    /* Drive direct HTTP/HTTPS temp-file audio/media state machine */
    if (q->direct_mode) {
        if (q->direct_pending_fail) {
            char msg[128];
            q->direct_pending_fail = false;
            snprintf(msg, sizeof msg, "%s", q->direct_err[0] ? q->direct_err : "Audio playback failed");
            set_error(q, msg);
            return;
        }
        if (q->direct_pending_open) {
            q->direct_pending_open = false;
            set_status(q, "Opening in QuickTime...");
            direct_open_movie(q);
            return;
        }
    }

    if (q->pending_fail) {
        char msg[128];
        snprintf(msg, sizeof msg, "%s", q->status_msg);
        set_error(q, msg);
        return;
    }
    if (q->pending_range) {
        uint64_t off = q->pending_range_off;
        int64_t end = q->pending_range_end;
        q->pending_range = false;
        q->pending_range_end = -1;
        if (q->scan.webm_mode) {
            /* Continue WebM EBML scanning sequentially across bounded Range chunks. */
            q->webm_chunk_start = off;
            char msg[96];
            if (q->scan.total_size > 0)
                snprintf(msg, sizeof msg, "Loading WebM Opus (%lu / %lu KB)...", (unsigned long)(off / 1024u),
                         (unsigned long)(q->scan.total_size / 1024u));
            else
                snprintf(msg, sizeof msg, "Loading WebM Opus (%lu KB)...", (unsigned long)(off / 1024u));
            set_status(q, msg);
        } else {
            au_mp4_scan_seek(&q->scan, off);
            if (q->scan.dash_mode) {
                char msg[64];
                snprintf(msg, sizeof msg, "Indexing DASH stream (%d)...", q->range_jumps);
                set_status(q, msg);
            } else {
                set_status(q, "Seeking movie index...");
            }
        }
        start_http_fetch(q, q->final_url ? q->final_url : q->url, (int64_t)off, end);
        return;
    }
    if (q->pending_open) {
        q->pending_open = false;
        set_status(q, "Opening in QuickTime...");
        open_movie_from_moov(q);
        return;
    }

    /* Drive background Save-as-.mov state transitions */
    if (q->saving) {
        if (q->save_pending_fail) {
            char msg[128];
            snprintf(msg, sizeof msg, "%s", q->save_err[0] ? q->save_err : "Could not save QuickTime movie.");
            abort_save_mov(q, true);
            show_alert_err(msg);
        } else if (q->save_pending_next) {
            q->save_pending_next = false;
            start_save_fetch(q);
        } else if (q->save_pending_finish) {
            short fref = q->save_fref;
            short vref = q->save_spec.vRefNum;
            uint64_t written = q->save_written;
            FSSpec spec = q->save_spec;
            q->save_fref = 0;
            q->save_pending_finish = false;
            q->saving = false;
            OSErr ferr = noErr;
            if (finalize_self_mov_file(fref, vref, written, q->saved_moov, q->saved_moov_len, &ferr)) {
                char body[160];
                char fname[64];
                size_t fn = spec.name[0];
                if (fn >= sizeof fname)
                    fn = sizeof(fname) - 1;
                memcpy(fname, spec.name + 1, fn);
                fname[fn] = 0;
                snprintf(body, sizeof body,
                         "Saved \"%s\" (%lu KB). Double-click it to open offline in QuickTime Player 6.", fname,
                         (unsigned long)((written + q->saved_moov_len) / 1024u));
                show_alert_note("QuickTime Movie Saved", body);
            } else {
                FSpDelete(&spec);
                char msg[96];
                snprintf(msg, sizeof msg, "Could not finalize QuickTime movie (error %d).", (int)ferr);
                show_alert_err(msg);
            }
        }
    }

    if (q->state == QT_PLAYING && q->mc) {
        GrafPtr saved;
        GetPort(&saved);
        SetPort((GrafPtr)q->win);
        QT.MCIdle(q->mc);
        if (q->movie && QT.MoviesTask)
            QT.MoviesTask(q->movie, 0);
        if (!q->auto_started && q->movie && QT.GetMovieLoadState && QT.MCDoAction &&
            QT.GetMovieLoadState(q->movie) >= kAuQtLoadStatePlayable) {
            QT.MCDoAction(q->mc, kAuQtMcActionPlay, (void *)0x00010000L);
            q->auto_started = true;
        }
        bool done = (q->hls_mode && q->movie && QT.IsMovieDone && QT.IsMovieDone(q->movie));
        SetPort(saved);

        if (q->hls_mode) {
            if (done && q->hls_next_movie) {
                AuQtMovie next_m = q->hls_next_movie;
                FSSpec next_s = q->hls_next_spec;
                q->hls_next_movie = NULL;
                q->hls_has_next_file = false;
                if (hls_attach_movie(q, next_m, &next_s))
                    hls_maybe_fetch_next(q);
                else
                    FSpDelete(&next_s);
            } else if (!q->hls_next_movie && !q->hls_xfer) {
                hls_maybe_fetch_next(q);
            }
        }
    }
}

void mac_qt_draw(MacQtPlayer *q)
{
    if (!q || q->state == QT_IDLE || au_irect_empty(q->clip_rect))
        return;

    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)q->win);

    if (q->state == QT_PLAYING && q->mc && q->mc_visible) {
        Rect cr = to_qd_rect(q->clip_rect);
        ClipRect(&cr);
        QT.MCDraw(q->mc, q->win);
        Rect all;
        GetWindowPortBounds(q->win, &all);
        ClipRect(&all);
        SetPort(saved);
        return;
    }

    /* Loading or error status box drawn directly inside the video rect. */
    Rect cr = to_qd_rect(q->clip_rect);
    ClipRect(&cr);
    RGBColor bg = {0x1818, 0x1818, 0x1818};
    RGBColor fg = {0xF0F0, 0xF0F0, 0xF0F0};
    RGBColor br = {0x5050, 0x5050, 0x5050};
    RGBBackColor(&bg);
    EraseRect(&cr);
    RGBForeColor(&br);
    FrameRect(&cr);
    RGBForeColor(&fg);
    TextFont(3); /* Geneva */
    TextSize(10);
    TextFace(0);
    Str255 ps;
    mac_pstr(q->status_msg[0] ? q->status_msg : "QuickTime", ps);
    short tw = StringWidth(ps);
    short cx = (short)((cr.left + cr.right - tw) / 2);
    short cy = (short)((cr.top + cr.bottom) / 2 + 4);
    if (cx < cr.left + 8)
        cx = (short)(cr.left + 8);
    MoveTo(cx, cy);
    DrawString(ps);
    ForeColor(blackColor);
    BackColor(whiteColor);
    Rect all;
    GetWindowPortBounds(q->win, &all);
    ClipRect(&all);
    SetPort(saved);
}

void mac_qt_activate(MacQtPlayer *q, bool on)
{
    if (!q || q->state != QT_PLAYING || !q->mc || !QT.MCActivate)
        return;
    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)q->win);
    QT.MCActivate(q->mc, q->win, on ? true : false);
    SetPort(saved);
}

bool mac_qt_event(MacQtPlayer *q, const EventRecord *ev)
{
    if (!q || q->state != QT_PLAYING || !q->mc || !q->mc_visible || !ev)
        return false;

    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)q->win);

    if (ev->what == mouseDown) {
        Point pt = ev->where;
        GlobalToLocal(&pt);
        Rect cr = to_qd_rect(q->clip_rect);
        if (!PtInRect(pt, &cr)) {
            SetPort(saved);
            return false;
        }
        (void)QT.MCIsPlayerEvent(q->mc, ev);
        SetPort(saved);
        return true; /* absorb clicks inside the player box */
    }

    if (ev->what == keyDown || ev->what == autoKey) {
        unsigned char ch = (unsigned char)(ev->message & charCodeMask);
        if (ch == ' ' || ch == 0x1C || ch == 0x1D || ch == 0x1E || ch == 0x1F) {
            bool used = QT.MCIsPlayerEvent(q->mc, ev) != 0;
            SetPort(saved);
            return used;
        }
    }

    SetPort(saved);
    return false;
}
