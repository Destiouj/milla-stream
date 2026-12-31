/* Live debug log streamer for Mac OS 9 -> host PC Python receiver.
 *
 * Non-blocking HTTP POST to MILLA_DEBUG_LOG_URL (default http://192.168.1.15:8765/log,
 * overridable by placing a plain text file named "Milla Debug" next to Milla).
 * Streams boot info, navigations, console lines, completed/failed/blocked network
 * requests, and periodic Performance + Memory snapshots. */
#include "debug_log_mac.h"

#include "browser/credits.h"
#include "browser/devtools.h"
#include "browser/netlog.h"
#include "browser/sysinfo.h"
#include "mac.h"
#include "net/headers.h"
#include "net/net.h"

#include <stdio.h>
#include <string.h>

#ifndef MILLA_DEBUG_LOG_URL
#define MILLA_DEBUG_LOG_URL "http://192.168.1.15:8765/log"
#endif

#define DBG_QUEUE_MAX   32768u
#define DBG_FLUSH_MS    1500u
#define DBG_PERF_MS     4000u
#define DBG_POLL_MS     500u

typedef struct DbgStream {
    bool enabled;
    char url[192];
    AuBuf queue;
    bool sending;
    AuHttpTransfer *xfer;
    int fails;
    uint32_t next_send_ms;
    uint32_t last_poll_ms;
    uint32_t last_perf_ms;

    /* Per-active-page tracking so we only emit new lines/requests. */
    const AuPage *tracked_page;
    char last_url[256];
    bool was_loading;
    uint32_t last_console_total;
    uint32_t last_net_seq;
} DbgStream;

static DbgStream g_dbg;

static void queue_append(const char *s, size_t n)
{
    if (!g_dbg.enabled || !s || !n)
        return;
    if (g_dbg.queue.len + n > DBG_QUEUE_MAX) {
        /* Drop oldest half if offline so debug logging never eats RAM. */
        size_t keep = DBG_QUEUE_MAX / 2;
        if (n >= keep) {
            au_buf_clear(&g_dbg.queue);
            s += n - keep;
            n = keep;
        } else if (g_dbg.queue.len > keep - n) {
            size_t drop = g_dbg.queue.len - (keep - n);
            memmove(g_dbg.queue.data, g_dbg.queue.data + drop, g_dbg.queue.len - drop);
            g_dbg.queue.len -= drop;
        }
    }
    au_buf_append(&g_dbg.queue, s, n);
}

static void queue_line(const char *s)
{
    if (!s)
        return;
    queue_append(s, strlen(s));
    queue_append("\n", 1);
}

static void cb_done(void *ctx, AuHttpTransfer *t, AuHttpError err)
{
    (void)ctx;
    (void)t;
    g_dbg.sending = false;
    g_dbg.xfer = NULL;
    uint32_t now = au_platform_time_ms();
    if (err == AU_HTTP_OK) {
        g_dbg.fails = 0;
        g_dbg.next_send_ms = now + DBG_FLUSH_MS;
    } else {
        g_dbg.fails++;
        uint32_t backoff = g_dbg.fails == 1 ? 4000u : g_dbg.fails == 2 ? 12000u : 30000u;
        g_dbg.next_send_ms = now + backoff;
    }
}

static void try_flush(uint32_t now)
{
    if (!g_dbg.enabled || g_dbg.sending || !g_dbg.queue.len || now < g_dbg.next_send_ms)
        return;
    AuNet *net = g_app ? au_app_net(g_app) : NULL;
    if (!net)
        return;

    size_t send_n = g_dbg.queue.len;
    if (send_n > 16384u)
        send_n = 16384u;

    AuHttpRequest rq;
    au_http_request_init(&rq, g_dbg.url);
    rq.method = "POST";
    rq.dest = AU_DEST_EMPTY;
    rq.mode = AU_MODE_NO_CORS;
    rq.no_cache = true;
    rq.omit_credentials = true;
    rq.total_timeout_ms = 5000;
    rq.body = au_body_from_bytes(g_dbg.queue.data, send_n, "text/plain");

    AuHttpCallbacks cb;
    memset(&cb, 0, sizeof cb);
    cb.done = cb_done;

    g_dbg.sending = true;
    g_dbg.xfer = au_http_start(net, &rq, &cb);
    au_http_request_free(&rq);
    if (!g_dbg.xfer) {
        g_dbg.sending = false;
        g_dbg.next_send_ms = now + 5000u;
        return;
    }
    if (send_n < g_dbg.queue.len) {
        memmove(g_dbg.queue.data, g_dbg.queue.data + send_n, g_dbg.queue.len - send_n);
        g_dbg.queue.len -= send_n;
    } else {
        au_buf_clear(&g_dbg.queue);
    }
}

static void load_override_url(void)
{
    snprintf(g_dbg.url, sizeof g_dbg.url, "%s", MILLA_DEBUG_LOG_URL);
    g_dbg.enabled = g_dbg.url[0] != 0;

    ProcessSerialNumber psn;
    if (GetCurrentProcess(&psn) != noErr)
        return;
    ProcessInfoRec pi;
    FSSpec app;
    memset(&pi, 0, sizeof pi);
    pi.processInfoLength = sizeof pi;
    pi.processAppSpec = &app;
    if (GetProcessInformation(&psn, &pi) != noErr)
        return;
    FSSpec cfg;
    if (FSMakeFSSpec(app.vRefNum, app.parID, (ConstStr255Param) "\pMilla Debug", &cfg) != noErr)
        return;
    short ref = 0;
    if (FSpOpenDF(&cfg, fsRdPerm, &ref) != noErr)
        return;
    char buf[192];
    long n = (long)(sizeof buf - 1);
    (void)FSRead(ref, &n, buf);
    FSClose(ref);
    if (n > 0) {
        buf[n] = 0;
        while (n > 0 && (buf[n - 1] == '\r' || buf[n - 1] == '\n' || buf[n - 1] == ' ' || buf[n - 1] == '\t'))
            buf[--n] = 0;
        if (buf[0] == '0' && buf[1] == 0) {
            g_dbg.enabled = false;
        } else if (strncmp(buf, "http://", 7) == 0 || strncmp(buf, "https://", 8) == 0) {
            snprintf(g_dbg.url, sizeof g_dbg.url, "%s", buf);
            g_dbg.enabled = true;
        }
    }
}

static AuPage *active_page(void)
{
    BrowserWin *b = browserwin_front();
    AuTab *t = b ? au_bw_active_tab(browserwin_model(b)) : NULL;
    return t ? t->page : NULL;
}

static void emit_perf(AuPage *p, uint32_t now, const char *tag)
{
    AuSysInfo sys;
    AuDevHostInfo h;
    AuBuf conn, rep;
    char mach[160];
    memset(&sys, 0, sizeof sys);
    memset(&h, 0, sizeof h);
    au_buf_init(&conn);
    au_buf_init(&rep);

    mac_sysinfo(&sys);
    au_sysinfo_line(&sys, mach, sizeof mach);
    h.machine = mach;
    h.build = au_build_identity();
    h.have_memory = true;
    h.partition_kb = sys.partition_kb;
    h.heap_free_kb = sys.heap_free_kb;
    h.heap_block_kb = sys.heap_block_kb;
    h.temp_free_kb = sys.temp_free_kb;
    h.temp_used_kb = (uint32_t)(mac_heap_temp_bytes() / 1024);
    AuHeapStats hs;
    au_heap_stats(&hs);
    h.long_kb = (uint32_t)(hs.long_bytes / 1024);
    h.long_temp_kb = (uint32_t)(mac_heap_long_temp_bytes() / 1024);
    h.temp_pins = (uint32_t)mac_temp_pins();
    mac_net_dev_info(&h, &conn);

    au_buf_printf(&rep, "[PERF %s]\n", tag);
    au_dev_perf_report(p, &h, now, &rep);
    queue_append(rep.data, rep.len);

    au_buf_free(&rep);
    au_buf_free(&conn);
}

void mac_debug_log_init(void)
{
    memset(&g_dbg, 0, sizeof g_dbg);
    au_buf_init(&g_dbg.queue);
    load_override_url();
    if (!g_dbg.enabled)
        return;

    AuSysInfo sys;
    AuBuf b;
    char mach[160];
    memset(&sys, 0, sizeof sys);
    au_buf_init(&b);
    mac_sysinfo(&sys);
    au_sysinfo_line(&sys, mach, sizeof mach);
    au_buf_printf(&b, "[BOOT] Milla %s | %s | part=%luKB free=%luKB temp=%luKB | light=%d flat=%d | UA=%s\n",
                  au_build_identity(), mach, (unsigned long)sys.partition_kb,
                  (unsigned long)sys.heap_free_kb, (unsigned long)sys.temp_free_kb,
                  g_browser && g_browser->prefs.light_mode ? 1 : 0,
                  g_browser && g_browser->prefs.flat_render ? 1 : 0,
                  g_browser ? au_prefs_user_agent(&g_browser->prefs) : "");
    queue_append(b.data, b.len);
    au_buf_free(&b);
}

void mac_debug_log_idle(void)
{
    if (!g_dbg.enabled)
        return;
    uint32_t now = au_platform_time_ms();
    if (now - g_dbg.last_poll_ms >= DBG_POLL_MS) {
        g_dbg.last_poll_ms = now;
        AuPage *p = active_page();
        if (p) {
            const char *url = au_page_url(p);
            bool page_changed = (p != g_dbg.tracked_page) || strcmp(url, g_dbg.last_url) != 0;
            if (page_changed) {
                g_dbg.tracked_page = p;
                snprintf(g_dbg.last_url, sizeof g_dbg.last_url, "%s", url);
                g_dbg.last_console_total = 0;
                g_dbg.last_net_seq = 0;
                g_dbg.was_loading = au_page_loading(p);
                g_dbg.last_perf_ms = now;
                AuBuf b;
                au_buf_init(&b);
                au_buf_printf(&b, "[NAV] %s (light=%d)", url, g_browser && g_browser->prefs.light_mode ? 1 : 0);
                queue_line(au_buf_cstr(&b));
                au_buf_free(&b);
            }

            /* Stream new console lines. */
            uint32_t ctot = au_page_console_total(p);
            if (ctot != g_dbg.last_console_total) {
                size_t cnt = au_page_console_count(p);
                uint32_t delta = ctot > g_dbg.last_console_total ? ctot - g_dbg.last_console_total : (uint32_t)cnt;
                size_t start = delta < cnt ? cnt - delta : 0;
                for (size_t i = start; i < cnt; i++) {
                    AuConsoleEntry ce;
                    if (au_dev_console_entry(p, i, &ce) && ce.text) {
                        AuBuf b;
                        au_buf_init(&b);
                        au_buf_printf(&b, "[CONSOLE %s] %s", au_dev_console_label(ce.level), ce.text);
                        queue_line(au_buf_cstr(&b));
                        au_buf_free(&b);
                    }
                }
                g_dbg.last_console_total = ctot;
            }

            /* Stream finished/failed/blocked network records. */
            const AuNetLog *nl = au_page_netlog(p);
            if (nl && nl->count > 0) {
                if (nl->first_seq <= 1 && nl->requests < g_dbg.last_net_seq)
                    g_dbg.last_net_seq = 0;
                for (uint32_t i = 0; i < nl->count; i++) {
                    const AuNetRecord *r = au_netlog_at(nl, i);
                    if (!r || r->state == AU_NETREC_PENDING || r->seq <= g_dbg.last_net_seq)
                        continue;
                    AuBuf row;
                    au_buf_init(&row);
                    au_buf_puts(&row, "[NET] ");
                    au_netlog_row(r, &row);
                    if (r->blocked_reason[0])
                        au_buf_printf(&row, " (%s)", r->blocked_reason);
                    queue_line(au_buf_cstr(&row));
                    au_buf_free(&row);
                    g_dbg.last_net_seq = r->seq;
                }
            }

            /* Periodic Performance + Memory snapshot while active/loading, and on load finish. */
            bool loading = au_page_loading(p);
            if (g_dbg.was_loading && !loading) {
                emit_perf(p, now, "load-done");
                g_dbg.last_perf_ms = now;
            } else if (now - g_dbg.last_perf_ms >= DBG_PERF_MS && (loading || g_dbg.queue.len > 0)) {
                emit_perf(p, now, loading ? "loading" : "tick");
                g_dbg.last_perf_ms = now;
            }
            g_dbg.was_loading = loading;
        }
    }
    try_flush(now);
}

bool mac_debug_log_busy(void)
{
    return g_dbg.enabled && g_dbg.sending;
}

void mac_debug_log_quit(void)
{
    if (g_dbg.xfer) {
        au_http_cancel(g_dbg.xfer);
        g_dbg.xfer = NULL;
    }
    g_dbg.sending = false;
    au_buf_free(&g_dbg.queue);
}
