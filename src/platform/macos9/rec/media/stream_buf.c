/* Direct HTTPS/HTTP and local-file sliding-window stream buffer for Recordilla. */
#include "stream_buf.h"

#include "core/core.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

enum {
    kFetchChunk = 384u * 1024u, /* 384 KB Keep-Alive chunks */
    kMinRefillRoom = 65536u,
    kMaxNetRetries = 4
};

struct StreamBuf {
    bool is_file;
    AuNet *net;
    char *url;
    char ua[160];

#ifdef RECORDILLA_MACOS9
    short mac_ref;
#else
    FILE *host_fp;
#endif

    uint8_t *buf;
    size_t cap;
    uint64_t win_start;
    size_t win_len;
    uint64_t total_len;
    bool got_eof;

    AuHttpTransfer *xfer;
    uint64_t fetch_start;
    uint64_t fetch_end;
    uint64_t fetch_got;
    int retries;
    bool pending_retry;
    bool no_range;

    bool has_err;
    char err_msg[160];
};

static uint64_t parse_content_range_total(const char *cr)
{
    if (!cr)
        return 0;
    const char *sl = strchr(cr, '/');
    if (!sl || !isdigit((unsigned char)sl[1]))
        return 0;
    uint64_t v = 0;
    const char *p = sl + 1;
    while (isdigit((unsigned char)*p)) {
        v = v * 10u + (uint64_t)(*p - '0');
        p++;
    }
    return v;
}

static void sb_cb_response(void *ctx, AuHttpTransfer *t, const AuHttpResponse *r)
{
    StreamBuf *sb = ctx;
    if (!sb || t != sb->xfer)
        return;
    if (r->status < 200 || r->status >= 300) {
        snprintf(sb->err_msg, sizeof sb->err_msg, "HTTP error %d", r->status);
        sb->has_err = true;
        sb->xfer = NULL;
        au_http_cancel(t);
        return;
    }
    const char *cr = r->headers ? au_headers_get(r->headers, "content-range") : NULL;
    uint64_t tot = parse_content_range_total(cr);
    if (tot > 0)
        sb->total_len = tot;
    else if (r->status == 200 && r->content_length > 0)
        sb->total_len = (uint64_t)r->content_length;

    if (r->status == 200 && sb->fetch_start > 0)
        sb->no_range = true;
}

static void sb_cb_data(void *ctx, AuHttpTransfer *t, const void *data, size_t len)
{
    StreamBuf *sb = ctx;
    if (!sb || t != sb->xfer || sb->has_err || !sb->buf || len == 0)
        return;
    sb->retries = 0;
    size_t room = sb->cap - sb->win_len;
    size_t copy = len > room ? room : len;
    if (copy > 0) {
        memcpy(sb->buf + sb->win_len, data, copy);
        sb->win_len += copy;
        sb->fetch_got += copy;
    }
    if (sb->win_len >= sb->cap && copy < len) {
        sb->xfer = NULL;
        au_http_cancel(t);
    }
}

static void sb_cb_done(void *ctx, AuHttpTransfer *t, AuNetError err)
{
    StreamBuf *sb = ctx;
    if (!sb || t != sb->xfer)
        return;
    sb->xfer = NULL;
    if (sb->has_err)
        return;
    if (err != AU_NET_OK) {
        if ((err == AU_NET_ERR_RESET || err == AU_NET_ERR_TIMEOUT) && !sb->no_range && sb->retries < kMaxNetRetries) {
            sb->retries++;
            sb->pending_retry = true;
            return;
        }
        snprintf(sb->err_msg, sizeof sb->err_msg, "Network error: %s", au_net_error_name(err));
        sb->has_err = true;
        return;
    }
    if (sb->fetch_got == 0 || (sb->total_len > 0 && sb->win_start + sb->win_len >= sb->total_len))
        sb->got_eof = true;
    else if (sb->total_len == 0 && sb->fetch_got < (sb->fetch_end - sb->fetch_start + 1u)) {
        sb->total_len = sb->win_start + sb->win_len;
        sb->got_eof = true;
    }
}

static void start_net_fetch(StreamBuf *sb)
{
    if (!sb || sb->is_file || !sb->net || !sb->url || sb->xfer || sb->has_err)
        return;
    uint64_t start = sb->win_start + sb->win_len;
    if (sb->total_len > 0 && start >= sb->total_len) {
        sb->got_eof = true;
        return;
    }
    size_t room = sb->cap - sb->win_len;
    if (room < kMinRefillRoom)
        return;
    uint64_t want = kFetchChunk;
    if (want > room)
        want = room;
    uint64_t end = start + want - 1u;
    if (sb->total_len > 0 && end >= sb->total_len)
        end = sb->total_len - 1u;

    AuHttpRequest rq;
    au_http_request_init(&rq, sb->url);
    rq.dest = AU_DEST_EMPTY;
    rq.mode = AU_MODE_NO_CORS;
    rq.no_cache = true;
    rq.allow_http_fallback = true;
    rq.range_start = (int64_t)start;
    rq.range_end = (int64_t)end;
    if (sb->ua[0])
        au_headers_set(&rq.headers, "User-Agent", sb->ua);

    AuHttpCallbacks cb;
    memset(&cb, 0, sizeof cb);
    cb.ctx = sb;
    cb.response = sb_cb_response;
    cb.data = sb_cb_data;
    cb.done = sb_cb_done;

    sb->fetch_start = start;
    sb->fetch_end = end;
    sb->fetch_got = 0;
    sb->pending_retry = false;
    sb->xfer = au_http_start(sb->net, &rq, &cb);
    au_http_request_free(&rq);
    if (!sb->xfer) {
        snprintf(sb->err_msg, sizeof sb->err_msg, "Could not start stream request");
        sb->has_err = true;
    }
}

static void fill_file_window(StreamBuf *sb, uint64_t target_off)
{
    if (!sb || !sb->is_file || !sb->buf)
        return;
    if (target_off >= sb->total_len) {
        sb->got_eof = true;
        return;
    }
    sb->win_start = target_off;
    sb->win_len = 0;
    uint64_t rem = sb->total_len - target_off;
    size_t want = rem > sb->cap ? sb->cap : (size_t)rem;
    if (want == 0)
        return;
#ifdef RECORDILLA_MACOS9
    if (SetFPos(sb->mac_ref, fsFromStart, (long)target_off) != noErr) {
        snprintf(sb->err_msg, sizeof sb->err_msg, "File seek error");
        sb->has_err = true;
        return;
    }
    long cnt = (long)want;
    OSErr err = FSRead(sb->mac_ref, &cnt, sb->buf);
    if (err != noErr && err != eofErr) {
        snprintf(sb->err_msg, sizeof sb->err_msg, "File read error %d", (int)err);
        sb->has_err = true;
        return;
    }
    sb->win_len = (cnt > 0) ? (size_t)cnt : 0;
#else
    if (fseek(sb->host_fp, (long)target_off, SEEK_SET) != 0) {
        snprintf(sb->err_msg, sizeof sb->err_msg, "File seek error");
        sb->has_err = true;
        return;
    }
    sb->win_len = fread(sb->buf, 1, want, sb->host_fp);
#endif
    if (sb->win_start + sb->win_len >= sb->total_len)
        sb->got_eof = true;
}

StreamBuf *stream_buf_open_url(AuNet *net, const char *url, const char *user_agent, uint64_t expected_len,
                               size_t window_cap)
{
    if (!net || !url || !url[0])
        return NULL;
    if (window_cap < 256u * 1024u)
        window_cap = 256u * 1024u;
    StreamBuf *sb = au_calloc(sizeof *sb);
    sb->is_file = false;
    sb->net = net;
    sb->url = au_strndup(url, strlen(url));
    snprintf(sb->ua, sizeof sb->ua, "%s", user_agent ? user_agent : "");
    sb->buf = au_alloc(window_cap);
    sb->cap = window_cap;
    sb->total_len = expected_len;
    start_net_fetch(sb);
    return sb;
}

#ifdef RECORDILLA_MACOS9
StreamBuf *stream_buf_open_mac_file(const FSSpec *spec, size_t window_cap)
{
    if (!spec)
        return NULL;
    short ref = 0;
    if (FSpOpenDF(spec, fsRdPerm, &ref) != noErr)
        return NULL;
    long eof = 0;
    if (GetEOF(ref, &eof) != noErr || eof <= 0) {
        FSClose(ref);
        return NULL;
    }
    if (window_cap < 256u * 1024u)
        window_cap = 256u * 1024u;
    StreamBuf *sb = au_calloc(sizeof *sb);
    sb->is_file = true;
    sb->mac_ref = ref;
    sb->total_len = (uint64_t)eof;
    sb->buf = au_alloc(window_cap);
    sb->cap = window_cap;
    fill_file_window(sb, 0);
    return sb;
}
#else
StreamBuf *stream_buf_open_host_file(const char *path, size_t window_cap)
{
    if (!path || !path[0])
        return NULL;
    FILE *fp = fopen(path, "rb");
    if (!fp)
        return NULL;
    fseek(fp, 0, SEEK_END);
    long eof = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (eof <= 0) {
        fclose(fp);
        return NULL;
    }
    if (window_cap < 256u * 1024u)
        window_cap = 256u * 1024u;
    StreamBuf *sb = au_calloc(sizeof *sb);
    sb->is_file = true;
    sb->host_fp = fp;
    sb->total_len = (uint64_t)eof;
    sb->buf = au_alloc(window_cap);
    sb->cap = window_cap;
    fill_file_window(sb, 0);
    return sb;
}
#endif

void stream_buf_close(StreamBuf *sb)
{
    if (!sb)
        return;
    if (sb->xfer) {
        au_http_cancel(sb->xfer);
        sb->xfer = NULL;
    }
    if (sb->is_file) {
#ifdef RECORDILLA_MACOS9
        if (sb->mac_ref)
            FSClose(sb->mac_ref);
#else
        if (sb->host_fp)
            fclose(sb->host_fp);
#endif
    }
    au_free(sb->url);
    au_free(sb->buf);
    au_free(sb);
}

void stream_buf_idle(StreamBuf *sb)
{
    if (!sb || sb->is_file || sb->has_err)
        return;
    if (sb->pending_retry && !sb->xfer) {
        start_net_fetch(sb);
        return;
    }
    /* Proactively keep window full ahead over HTTP/1.1 Keep-Alive */
    if (!sb->xfer && !sb->got_eof && (sb->cap - sb->win_len) >= kFetchChunk)
        start_net_fetch(sb);
}

bool stream_buf_peek(StreamBuf *sb, uint64_t offset, size_t size, const uint8_t **out_ptr)
{
    if (!sb || !sb->buf || sb->has_err)
        return false;
    if (size == 0) {
        if (out_ptr)
            *out_ptr = sb->buf;
        return true;
    }
    if (offset >= sb->win_start && offset + (uint64_t)size <= sb->win_start + (uint64_t)sb->win_len) {
        if (out_ptr)
            *out_ptr = sb->buf + (size_t)(offset - sb->win_start);
        return true;
    }
    if (sb->is_file) {
        if (offset + (uint64_t)size > sb->total_len)
            return false;
        fill_file_window(sb, offset);
        if (!sb->has_err && offset >= sb->win_start &&
            offset + (uint64_t)size <= sb->win_start + (uint64_t)sb->win_len) {
            if (out_ptr)
                *out_ptr = sb->buf + (size_t)(offset - sb->win_start);
            return true;
        }
        return false;
    }

    /* Network stream: if target is inside the current window's future range, let fetch continue */
    if (offset >= sb->win_start && offset + (uint64_t)size <= sb->win_start + (uint64_t)sb->cap) {
        if (!sb->xfer && !sb->got_eof)
            start_net_fetch(sb);
        return false;
    }
    /* Target is outside current window (seek or sample bigger than remaining room): reposition */
    stream_buf_seek(sb, offset);
    return false;
}

void stream_buf_consume_to(StreamBuf *sb, uint64_t min_off)
{
    if (!sb || sb->is_file || sb->has_err)
        return;
    if (min_off <= sb->win_start)
        return;
    /* Only compact when free room drops below one chunk, avoiding constant memmoves */
    if ((sb->cap - sb->win_len) >= kFetchChunk)
        return;
    uint64_t drop64 = min_off - sb->win_start;
    if (drop64 >= sb->win_len) {
        /* Only reset if no transfer is actively appending at win_start + win_len */
        if (!sb->xfer) {
            sb->win_start = min_off;
            sb->win_len = 0;
        }
        return;
    }
    size_t drop = (size_t)drop64;
    if (drop >= kMinRefillRoom) {
        memmove(sb->buf, sb->buf + drop, sb->win_len - drop);
        sb->win_len -= drop;
        sb->win_start += drop;
        if (!sb->xfer && !sb->got_eof && (sb->cap - sb->win_len) >= kFetchChunk)
            start_net_fetch(sb);
    }
}

void stream_buf_seek(StreamBuf *sb, uint64_t offset)
{
    if (!sb || sb->has_err)
        return;
    if (offset >= sb->win_start && offset < sb->win_start + sb->win_len)
        return;
    sb->got_eof = false;
    if (sb->is_file) {
        fill_file_window(sb, offset);
        return;
    }
    if (sb->xfer) {
        au_http_cancel(sb->xfer);
        sb->xfer = NULL;
    }
    sb->win_start = offset;
    sb->win_len = 0;
    sb->retries = 0;
    sb->pending_retry = false;
    start_net_fetch(sb);
}

uint64_t stream_buf_total_len(const StreamBuf *sb) { return sb ? sb->total_len : 0; }

size_t stream_buf_buffered_ahead(const StreamBuf *sb, uint64_t from_off)
{
    if (!sb || from_off < sb->win_start || from_off >= sb->win_start + sb->win_len)
        return 0;
    return (size_t)((sb->win_start + sb->win_len) - from_off);
}

bool stream_buf_eof(const StreamBuf *sb, uint64_t offset)
{
    if (!sb)
        return true;
    if (sb->total_len > 0 && offset >= sb->total_len)
        return true;
    return sb->got_eof && offset >= sb->win_start + sb->win_len;
}

bool stream_buf_has_error(const StreamBuf *sb) { return sb && sb->has_err; }
const char *stream_buf_error(const StreamBuf *sb) { return sb ? sb->err_msg : ""; }
bool stream_buf_is_fetching(const StreamBuf *sb) { return sb && sb->xfer != NULL; }
bool stream_buf_is_local(const StreamBuf *sb) { return sb && sb->is_file; }
