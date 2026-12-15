/* Recordilla ('RCDL') Apple Event IPC client for Milla on Mac OS 9.
 *
 * Automatically finds or launches Recordilla and sends 'RCDL'/'PLAY' Apple
 * Events so Milla streams HTTP/HTTPS MP4/M4V/M4A/MOV media natively through
 * Recordilla with zero QuickTime 6, zero H264 Classic, and zero loopback. */
#ifndef AURA_MACOS9_REC_MAC_H
#define AURA_MACOS9_REC_MAC_H

#include <stdbool.h>

/* True if Recordilla ('RCDL') is currently running or found on disk. */
bool mac_rec_available(void);

/* True if url is an http:// or https:// MP4/M4V/MOV/M4A stream that
 * Recordilla can play natively (excludes HLS .m3u8, WebM, and MP3/WAV/AIFF). */
bool mac_rec_supports_url(const char *url);

/* Hands off url to Recordilla via 'RCDL'/'PLAY' Apple Event, launching
 * Recordilla automatically if it is installed but not running.
 * Returns false if Recordilla is unavailable or the send failed. */
bool mac_rec_play(const char *url, const char *user_agent, const char *title, bool audio_only);

/* Sends 'RCDL'/'STOP' to Recordilla if it is currently running. */
void mac_rec_stop(void);

#endif
