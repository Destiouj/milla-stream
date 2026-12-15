/* Embedded in-page Recordilla player for Milla on Mac OS 9. */
#include "rec_mac.h"

#include "core/core.h"
#include "mac.h"
#include "media/hls.h"
#include "rec/rec_player.h"

#include <string.h>

struct MacRecPlayer {
    WindowPtr win;
    RecPlayer *player;
    char *url;
    AuIRect doc_rect;
    AuIRect page_rect;
    int scroll_x;
    int scroll_y;
    AuIRect win_rect;
    AuIRect clip_rect;
};

static bool ci_has_suffix(const char *url, const char *ext)
{
    if (!url || !ext)
        return false;
    const char *end = url;
    while (*end && *end != '?' && *end != '#')
        end++;
    size_t el = strlen(ext);
    size_t ul = (size_t)(end - url);
    if (ul < el)
        return false;
    return au_ieq(end - el, el, ext, el);
}

static bool ci_contains(const char *s, const char *needle)
{
    if (!s || !needle || !needle[0])
        return false;
    size_t sl = strlen(s);
    size_t nl = strlen(needle);
    if (sl < nl)
        return false;
    for (size_t i = 0; i <= sl - nl; i++) {
        if (au_ieq(s + i, nl, needle, nl))
            return true;
    }
    return false;
}

static Rect to_qd_rect(AuIRect r)
{
    Rect q;
    SetRect(&q, (short)r.x0, (short)r.y0, (short)r.x1, (short)r.y1);
    return q;
}

static void compute_rects(MacRecPlayer *r)
{
    int x0 = r->doc_rect.x0 - r->scroll_x + r->page_rect.x0;
    int y0 = r->doc_rect.y0 - r->scroll_y + r->page_rect.y0;
    int x1 = r->doc_rect.x1 - r->scroll_x + r->page_rect.x0;
    int y1 = r->doc_rect.y1 - r->scroll_y + r->page_rect.y0;
    if (x1 - x0 < 200)
        x1 = x0 + 200;
    if (y1 - y0 < 28)
        y1 = y0 + 28;
    r->win_rect = (AuIRect){x0, y0, x1, y1};
    r->clip_rect = au_irect_intersect(r->win_rect, r->page_rect);
    if (r->player) {
        Rect wr = to_qd_rect(r->win_rect);
        Rect cr = to_qd_rect(r->clip_rect);
        rec_player_set_rect(r->player, &wr);
        rec_player_set_clip(r->player, &cr);
    }
}

void mac_rec_init(void)
{
    rec_player_global_init();
}

bool mac_rec_any_active(void)
{
    return rec_player_any_active();
}

bool mac_rec_supports_url(const char *url)
{
    if (!url || !url[0])
        return false;
    size_t len = strlen(url);
    bool is_http = (len >= 7 && au_ieq(url, 7, "http://", 7)) ||
                   (len >= 8 && au_ieq(url, 8, "https://", 8));
    if (!is_http)
        return false;
    /* Embedded Recordilla streams H.264 + AAC + Opus inside MP4/M4V/MOV/M4A/DASH
     * and WebM containers over HTTP/HTTPS with zero full-file download.
     * Keep HLS (.m3u8) and MP3/WAV/AIFF (e.g. Spotify previews) on QuickTime. */
    if (au_hls_is_playlist(NULL, url))
        return false;
    if (ci_has_suffix(url, ".mp3") || ci_has_suffix(url, ".wav") || ci_has_suffix(url, ".aif") ||
        ci_has_suffix(url, ".aiff") || ci_has_suffix(url, ".ogg"))
        return false;
    if (ci_contains(url, "mp3-preview") || ci_contains(url, "scdn.co/"))
        return false;
    return true;
}

MacRecPlayer *mac_rec_new(WindowPtr win)
{
    MacRecPlayer *r = au_calloc(sizeof *r);
    r->win = win;
    return r;
}

void mac_rec_stop(MacRecPlayer *r)
{
    if (!r)
        return;
    if (r->player)
        rec_player_stop(r->player);
    au_free(r->url);
    r->url = NULL;
    r->win_rect = (AuIRect){0, 0, 0, 0};
    r->clip_rect = (AuIRect){0, 0, 0, 0};
}

void mac_rec_free(MacRecPlayer *r)
{
    if (!r)
        return;
    mac_rec_stop(r);
    if (r->player) {
        rec_player_free(r->player);
        r->player = NULL;
    }
    au_free(r);
}

bool mac_rec_play(MacRecPlayer *r, const char *url, const char *user_agent, const char *title, AuIRect doc_rect,
                  AuIRect page_rect, int scroll_x, int scroll_y)
{
    if (!r || !url || !url[0])
        return false;
    AuNet *net = g_app ? au_app_net(g_app) : NULL;
    if (!net)
        return false;
    if (!r->player) {
        r->player = rec_player_new(r->win, net);
        if (!r->player)
            return false;
    }

    /* Deduplicate repeated JS play() calls for the same active stream. */
    if (rec_player_is_busy(r->player) && r->url && strcmp(r->url, url) == 0) {
        r->doc_rect = doc_rect;
        r->page_rect = page_rect;
        r->scroll_x = scroll_x;
        r->scroll_y = scroll_y;
        compute_rects(r);
        rec_player_draw(r->player);
        return true;
    }

    mac_rec_stop(r);
    r->doc_rect = doc_rect;
    r->page_rect = page_rect;
    r->scroll_x = scroll_x;
    r->scroll_y = scroll_y;
    compute_rects(r);

    RecStreamSpec spec;
    memset(&spec, 0, sizeof spec);
    spec.primary_url = url;
    spec.user_agent = user_agent;
    spec.title = (title && title[0]) ? title : url;
    spec.want_video = (doc_rect.y1 - doc_rect.y0) > 48;
    spec.fullscreen = false;

    Rect wr = to_qd_rect(r->win_rect);
    Rect cr = to_qd_rect(r->clip_rect);
    rec_player_set_clip(r->player, &cr);
    if (!rec_player_play_stream(r->player, &spec, &wr))
        return false;

    r->url = au_strndup(url, strlen(url));
    rec_player_draw(r->player);
    return true;
}

void mac_rec_layout(MacRecPlayer *r, AuIRect page_rect, int scroll_x, int scroll_y)
{
    if (!r || !mac_rec_is_active(r))
        return;
    r->page_rect = page_rect;
    r->scroll_x = scroll_x;
    r->scroll_y = scroll_y;
    compute_rects(r);
}

AuIRect mac_rec_visible_rect(const MacRecPlayer *r)
{
    if (!r || !mac_rec_is_active(r))
        return (AuIRect){0, 0, 0, 0};
    return r->clip_rect;
}

bool mac_rec_is_active(const MacRecPlayer *r)
{
    return r && r->player && rec_player_is_active(r->player);
}

bool mac_rec_is_fullscreen(const MacRecPlayer *r)
{
    return r && r->player && rec_player_is_fullscreen(r->player);
}

void mac_rec_idle(MacRecPlayer *r)
{
    if (r && r->player)
        rec_player_idle(r->player);
}

void mac_rec_draw(MacRecPlayer *r)
{
    if (r && r->player && rec_player_is_active(r->player))
        rec_player_draw(r->player);
}

bool mac_rec_event(MacRecPlayer *r, const EventRecord *ev)
{
    if (!r || !r->player || !rec_player_is_active(r->player))
        return false;
    return rec_player_event(r->player, ev);
}
