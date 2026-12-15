/* Embedded in-page Recordilla player for Milla on Mac OS 9.
 *
 * Streams HTTP and HTTPS MP4 (H.264 + AAC), M4V, MOV, M4A (progressive & DASH),
 * and WebM (Opus) directly inside the BrowserWin's page rect using a 512 KB - 2 MB
 * RAM sliding window: zero QuickTime 6, zero external window, zero full download. */
#ifndef AURA_MACOS9_REC_MAC_H
#define AURA_MACOS9_REC_MAC_H

#include "core/core.h"
#include "paint/paint.h"

#include <Multiverse.h>
#include <stdbool.h>

typedef struct MacRecPlayer MacRecPlayer;

/* Initializes global Recordilla decoder/blit tables once at launch. */
void mac_rec_init(void);
/* True when any browser window currently has an actively buffering/playing Recordilla stream. */
bool mac_rec_any_active(void);
/* True if url is an http:// or https:// MP4/M4V/MOV/M4A/WebM stream supported natively. */
bool mac_rec_supports_url(const char *url);

MacRecPlayer *mac_rec_new(WindowPtr win);
void mac_rec_free(MacRecPlayer *r);

/* Starts live-streaming url directly inside doc_rect (document coordinates). */
bool mac_rec_play(MacRecPlayer *r, const char *url, const char *user_agent, const char *title, AuIRect doc_rect,
                  AuIRect page_rect, int scroll_x, int scroll_y);
/* Stops playback and frees stream buffers/decoders immediately. */
void mac_rec_stop(MacRecPlayer *r);

/* Updates the embedded player's window rect and page clip after scroll or resize. */
void mac_rec_layout(MacRecPlayer *r, AuIRect page_rect, int scroll_x, int scroll_y);
/* Current visible clipped window rect to exclude from BrowserWin's CopyBits. */
AuIRect mac_rec_visible_rect(const MacRecPlayer *r);
/* True while a stream is buffering, playing, or showing an error box in the page. */
bool mac_rec_is_active(const MacRecPlayer *r);
/* True while the embedded player is currently in fullscreen mode. */
bool mac_rec_is_fullscreen(const MacRecPlayer *r);

void mac_rec_idle(MacRecPlayer *r);
void mac_rec_draw(MacRecPlayer *r);
bool mac_rec_event(MacRecPlayer *r, const EventRecord *ev);

#endif
