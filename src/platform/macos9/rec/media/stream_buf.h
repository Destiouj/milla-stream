/* Direct HTTPS/HTTP and local-file sliding-window stream buffer for Recordilla.
 *
 * Replaces QuickTime 6's URLDataHandler and 127.0.0.1 loopback proxy:
 *   - Streams directly from AuNet (Open Transport + mbedTLS TLS 1.3) into a
 *     contiguous RAM sliding window using HTTP/1.1 Keep-Alive Range requests.
 *   - Zero loopback sockets, zero hard drive writes during network streaming.
 *   - Supports local files seamlessly through the exact same peek/seek API. */
#ifndef RECORDILLA_STREAM_BUF_H
#define RECORDILLA_STREAM_BUF_H

#include "net/net.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef RECORDILLA_MACOS9
#include <Multiverse.h>
#endif

typedef struct StreamBuf StreamBuf;

/* Opens a remote HTTP/HTTPS stream with a RAM sliding window of window_cap bytes
 * (e.g. 2 MB for video/muxed, 512 KB for audio). */
StreamBuf *stream_buf_open_url(AuNet *net, const char *url, const char *user_agent, uint64_t expected_len,
                               size_t window_cap);

#ifdef RECORDILLA_MACOS9
/* Opens a local Mac OS 9 file (by FSSpec) using the same sliding window API. */
StreamBuf *stream_buf_open_mac_file(const FSSpec *spec, size_t window_cap);
#else
/* Opens a local file on host (for unit tests). */
StreamBuf *stream_buf_open_host_file(const char *path, size_t window_cap);
#endif

void stream_buf_close(StreamBuf *sb);

/* Drives background prefetching and retries (call once per event-loop turn). */
void stream_buf_idle(StreamBuf *sb);

/* Returns true if [offset, offset + size) is currently in RAM, setting *out_ptr
 * to a zero-copy pointer inside the sliding window. If not yet cached, triggers
 * fetching if idle and returns false. */
bool stream_buf_peek(StreamBuf *sb, uint64_t offset, size_t size, const uint8_t **out_ptr);

/* Notifies the buffer that all active readers have advanced to at least min_off,
 * allowing safe forward compaction and background read-ahead refills. */
void stream_buf_consume_to(StreamBuf *sb, uint64_t min_off);

/* Seeks the sliding window to offset. Instant (0 ms) if already buffered;
 * otherwise cancels in-flight fetch and starts a fresh Range request at offset. */
void stream_buf_seek(StreamBuf *sb, uint64_t offset);

uint64_t stream_buf_total_len(const StreamBuf *sb);
size_t stream_buf_buffered_ahead(const StreamBuf *sb, uint64_t from_off);
bool stream_buf_eof(const StreamBuf *sb, uint64_t offset);
bool stream_buf_has_error(const StreamBuf *sb);
const char *stream_buf_error(const StreamBuf *sb);
bool stream_buf_is_fetching(const StreamBuf *sb);
bool stream_buf_is_local(const StreamBuf *sb);

#endif
