/* Direct OS94Ever compressed debug-report uploader for Help -> Report a Problem.
 *
 * Uses a 2-step HTTPS handshake against https://os94ever.arph.org/api/:
 *   1. GET /api/nonce   (Milla User-Agent check -> HMAC nonce + PoW bits)
 *   2. POST /api/report (solves lightweight SHA-256 PoW, scrubs sensitive URL
 *                        queries/headers, uploads compressed-side .txt report)
 */
#include "github_mac.h"

#include "browser/credits.h"
#include "core/hash.h"
#include "mac.h"
#include "net/headers.h"
#include "net/net.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REPORT_NONCE_URL "https://os94ever.arph.org/api/nonce"
#define REPORT_POST_URL  "https://os94ever.arph.org/api/report"
#define REPORT_MAX_BODY  64000u

typedef enum {
    RPT_IDLE = 0,
    RPT_NONCE,
    RPT_POST
} RptPhase;

typedef struct ReportUpload {
    RptPhase phase;
    AuHttpTransfer *xfer;
    int status;
    AuBuf resp;
    char *title;
    char *summary;
    AuBuf body;
    bool pending_done;
    bool pending_err;
    char err_msg[192];
} ReportUpload;

static ReportUpload g_rpt;

/* DLOG 201 (the shared text prompt dialog in aura.r). */
enum { DLG_OK = 1, DLG_CANCEL, DLG_TEXT, DLG_LABEL, DLG_CASE };

static char *prompt_line(const char *prompt, const char *initial)
{
    DialogPtr d = GetNewDialog(201, NULL, (WindowPtr)-1);
    if (!d)
        return NULL;
    short type;
    Handle h;
    Rect r;
    Str255 p;
    mac_pstr(initial ? initial : "", p);
    GetDialogItem(d, DLG_TEXT, &type, &h, &r);
    SetDialogItemText(h, p);
    SelectDialogItemText(d, DLG_TEXT, 0, 32767);
    mac_pstr(prompt ? prompt : "", p);
    GetDialogItem(d, DLG_LABEL, &type, &h, &r);
    SetDialogItemText(h, p);
    HideDialogItem(d, DLG_CASE);
    SetDialogDefaultItem(d, DLG_OK);
    SetDialogCancelItem(d, DLG_CANCEL);
    ShowWindow((WindowPtr)d);
    short hit = 0;
    while (hit != DLG_OK && hit != DLG_CANCEL)
        ModalDialog(NULL, &hit);
    char *out = NULL;
    if (hit == DLG_OK) {
        GetDialogItem(d, DLG_TEXT, &type, &h, &r);
        GetDialogItemText(h, p);
        out = mac_roman_to_utf8((const char *)p + 1, p[0]);
    }
    DisposeDialog(d);
    return out;
}

static void show_err(const char *msg)
{
    Str255 p;
    mac_pstr(msg ? msg : "Could not upload debug report.", p);
    ParamText(p, (ConstStringPtr) "\p", (ConstStringPtr) "\p", (ConstStringPtr) "\p");
    InitCursor();
    StopAlert(132, NULL);
}

static void show_note(const char *title, const char *body)
{
    Str255 pt, pb;
    mac_pstr(title ? title : "Debug Report", pt);
    mac_pstr(body ? body : "", pb);
    ParamText(pt, pb, (ConstStringPtr) "\p", (ConstStringPtr) "\p");
    InitCursor();
    NoteAlert(137, NULL);
}

static void clear_payload(void)
{
    au_free(g_rpt.title);
    g_rpt.title = NULL;
    au_free(g_rpt.summary);
    g_rpt.summary = NULL;
    au_buf_free(&g_rpt.body);
    au_buf_init(&g_rpt.body);
}

static void json_append_escaped(AuBuf *out, const char *s, size_t n)
{
    au_buf_putc(out, '"');
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"')
            au_buf_puts(out, "\\\"");
        else if (c == '\\')
            au_buf_puts(out, "\\\\");
        else if (c == '\n')
            au_buf_puts(out, "\\n");
        else if (c == '\r')
            au_buf_puts(out, "\\r");
        else if (c == '\t')
            au_buf_puts(out, "\\t");
        else if (c < 0x20)
            au_buf_printf(out, "\\u%04x", (unsigned)c);
        else
            au_buf_putc(out, (char)c);
    }
    au_buf_putc(out, '"');
}

static bool json_extract_str(const char *json, size_t len, const char *key, char *out, size_t cap)
{
    if (!json || !key || !out || cap < 2)
        return false;
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    size_t plen = strlen(pat);
    for (size_t i = 0; i + plen + 2 < len; i++) {
        if (memcmp(json + i, pat, plen) != 0)
            continue;
        size_t j = i + plen;
        while (j < len && (json[j] == ' ' || json[j] == '\t' || json[j] == '\r' || json[j] == '\n'))
            j++;
        if (j >= len || json[j] != ':')
            continue;
        j++;
        while (j < len && (json[j] == ' ' || json[j] == '\t' || json[j] == '\r' || json[j] == '\n'))
            j++;
        if (j >= len || json[j] != '"')
            continue;
        j++;
        size_t o = 0;
        while (j < len && json[j] != '"' && o + 1 < cap) {
            if (json[j] == '\\' && j + 1 < len) {
                j++;
                if (json[j] == 'n')
                    out[o++] = ' ';
                else
                    out[o++] = json[j];
            } else {
                out[o++] = json[j];
            }
            j++;
        }
        out[o] = 0;
        return o > 0;
    }
    return false;
}

static bool json_extract_long(const char *json, size_t len, const char *key, long *out)
{
    if (!json || !key || !out)
        return false;
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    size_t plen = strlen(pat);
    for (size_t i = 0; i + plen + 1 < len; i++) {
        if (memcmp(json + i, pat, plen) != 0)
            continue;
        size_t j = i + plen;
        while (j < len && (json[j] == ' ' || json[j] == '\t' || json[j] == '\r' || json[j] == '\n'))
            j++;
        if (j >= len || json[j] != ':')
            continue;
        j++;
        while (j < len && (json[j] == ' ' || json[j] == '\t' || json[j] == '\r' || json[j] == '\n'))
            j++;
        if (j >= len || (!isdigit((unsigned char)json[j]) && json[j] != '-'))
            continue;
        *out = strtol(json + j, NULL, 10);
        return true;
    }
    return false;
}

/* Scrubs sensitive URL query strings (?token=...) and Cookie/Authorization lines. */
static void append_scrubbed_report(AuBuf *out, const char *s, size_t len, size_t cap)
{
    size_t i = 0;
    while (i < len && out->len < cap) {
        if ((i == 0 || s[i - 1] == '\n' || s[i - 1] == '\r') &&
            ((len - i >= 14 && au_ieq(s + i, 14, "Authorization:", 14)) ||
             (len - i >= 7 && au_ieq(s + i, 7, "Cookie:", 7)) ||
             (len - i >= 11 && au_ieq(s + i, 11, "Set-Cookie:", 11)))) {
            while (i < len && s[i] != ':' && out->len < cap)
                au_buf_putc(out, s[i++]);
            if (i < len && s[i] == ':')
                au_buf_putc(out, s[i++]);
            au_buf_puts(out, " [redacted]");
            while (i < len && s[i] != '\n' && s[i] != '\r')
                i++;
            continue;
        }
        if ((len - i >= 7 && au_ieq(s + i, 7, "http://", 7)) ||
            (len - i >= 8 && au_ieq(s + i, 8, "https://", 8))) {
            while (i < len && out->len < cap) {
                unsigned char c = (unsigned char)s[i];
                if (c <= ' ' || c == '"' || c == '\'' || c == '>' || c == ')')
                    break;
                if (c == '?') {
                    au_buf_puts(out, "?[redacted]");
                    while (i < len) {
                        unsigned char q = (unsigned char)s[i];
                        if (q <= ' ' || q == '"' || q == '\'' || q == '>' || q == ')' || q == '#')
                            break;
                        i++;
                    }
                    continue;
                }
                au_buf_putc(out, s[i++]);
            }
            continue;
        }
        au_buf_putc(out, s[i++]);
    }
    if (i < len)
        au_buf_puts(out, "\n[Report truncated at 64 KB]\n");
}

static bool has_zero_bits(const uint8_t digest[32], int bits)
{
    int full = bits / 8;
    int rem = bits % 8;
    for (int i = 0; i < full; i++) {
        if (digest[i] != 0)
            return false;
    }
    if (rem > 0) {
        uint8_t mask = (uint8_t)((0xFFu << (8 - rem)) & 0xFFu);
        if ((digest[full] & mask) != 0)
            return false;
    }
    return true;
}

static unsigned long solve_pow(const char *nonce, int bits)
{
    if (bits < 0)
        bits = 0;
    if (bits > 20)
        bits = 20;
    char buf[128];
    uint8_t digest[32];
    for (unsigned long n = 0; n < 2000000UL; n++) {
        int len = snprintf(buf, sizeof buf, "%s:%lu", nonce, n);
        if (len <= 0)
            break;
        au_sha256(buf, (size_t)len, digest);
        if (has_zero_bits(digest, bits))
            return n;
    }
    return 0;
}

static void cb_response(void *ctx, AuHttpTransfer *t, const AuHttpResponse *r)
{
    (void)ctx;
    if (t != g_rpt.xfer)
        return;
    g_rpt.status = r->status;
}

static void cb_data(void *ctx, AuHttpTransfer *t, const void *data, size_t len)
{
    (void)ctx;
    if (t != g_rpt.xfer)
        return;
    if (g_rpt.resp.len < 16384u) {
        size_t take = len;
        if (g_rpt.resp.len + take > 16384u)
            take = 16384u - g_rpt.resp.len;
        au_buf_append(&g_rpt.resp, data, take);
    }
}

static void cb_done(void *ctx, AuHttpTransfer *t, AuNetError err)
{
    (void)ctx;
    if (t != g_rpt.xfer)
        return;
    g_rpt.xfer = NULL;
    if (err != AU_NET_OK) {
        g_rpt.phase = RPT_IDLE;
        snprintf(g_rpt.err_msg, sizeof g_rpt.err_msg, "Network error sending report: %s", au_net_error_name(err));
        g_rpt.pending_err = true;
        return;
    }
    g_rpt.pending_done = true;
}

static void start_post_with_nonce(const char *nonce, long ts, const char *sig, unsigned long pow_val)
{
    AuNet *net = g_app ? au_app_net(g_app) : NULL;
    if (!net) {
        g_rpt.phase = RPT_IDLE;
        snprintf(g_rpt.err_msg, sizeof g_rpt.err_msg, "Network stack is not ready.");
        g_rpt.pending_err = true;
        return;
    }

    AuBuf json;
    au_buf_init(&json);
    au_buf_puts(&json, "{\"nonce\":");
    json_append_escaped(&json, nonce, strlen(nonce));
    au_buf_printf(&json, ",\"ts\":%ld,\"sig\":", ts);
    json_append_escaped(&json, sig, strlen(sig));
    au_buf_printf(&json, ",\"pow\":%lu,\"version\":", pow_val);
    json_append_escaped(&json, AU_VERSION, strlen(AU_VERSION));
    au_buf_puts(&json, ",\"title\":");
    json_append_escaped(&json, g_rpt.title ? g_rpt.title : "", g_rpt.title ? strlen(g_rpt.title) : 0);
    au_buf_puts(&json, ",\"summary\":");
    json_append_escaped(&json, g_rpt.summary ? g_rpt.summary : "", g_rpt.summary ? strlen(g_rpt.summary) : 0);
    au_buf_puts(&json, ",\"report\":");
    json_append_escaped(&json, g_rpt.body.data ? g_rpt.body.data : "", g_rpt.body.len);
    au_buf_putc(&json, '}');

    au_buf_free(&g_rpt.resp);
    au_buf_init(&g_rpt.resp);
    g_rpt.status = 0;
    g_rpt.pending_done = false;
    g_rpt.pending_err = false;
    g_rpt.phase = RPT_POST;

    AuHttpRequest rq;
    au_http_request_init(&rq, REPORT_POST_URL);
    rq.method = "POST";
    rq.dest = AU_DEST_EMPTY;
    rq.mode = AU_MODE_NO_CORS;
    rq.no_cache = true;
    rq.omit_credentials = true;
    rq.allow_http_fallback = false;
    rq.total_timeout_ms = 25000;
    au_headers_set(&rq.headers, "User-Agent", AU_DEFAULT_USER_AGENT);
    au_headers_add(&rq.headers, "Accept", "application/json");
    rq.body = au_body_from_bytes(json.data, json.len, "application/json");
    au_buf_free(&json);

    AuHttpCallbacks cb;
    memset(&cb, 0, sizeof cb);
    cb.response = cb_response;
    cb.data = cb_data;
    cb.done = cb_done;

    g_rpt.xfer = au_http_start(net, &rq, &cb);
    au_http_request_free(&rq);
    if (!g_rpt.xfer) {
        g_rpt.phase = RPT_IDLE;
        snprintf(g_rpt.err_msg, sizeof g_rpt.err_msg, "Could not start HTTPS upload to os94ever.arph.org.");
        g_rpt.pending_err = true;
    }
}

void mac_github_post_issue(const char *suggested_title, const char *report, size_t report_len)
{
    if (!report || report_len == 0) {
        show_err("There is no report text to upload.");
        return;
    }
    if (g_rpt.phase != RPT_IDLE) {
        show_note("Upload In Progress", "Milla is already sending a debug report to os94ever.arph.org.");
        return;
    }
    AuNet *net = g_app ? au_app_net(g_app) : NULL;
    if (!net) {
        show_err("Network stack is not ready yet.");
        return;
    }

    char def_title[128];
    if (suggested_title && suggested_title[0])
        snprintf(def_title, sizeof def_title, "%s", suggested_title);
    else
        snprintf(def_title, sizeof def_title, "Milla %s problem report", AU_VERSION);
    char *title = prompt_line("Report title (sent to OS94Ever):", def_title);
    if (!title)
        return;
    if (!title[0]) {
        au_free(title);
        title = au_strndup(def_title, strlen(def_title));
    }

    char *summary = prompt_line("Short description (optional, OK to skip):", "");
    if (!summary) {
        au_free(title);
        return;
    }

    clear_payload();
    g_rpt.title = title;
    g_rpt.summary = summary;
    append_scrubbed_report(&g_rpt.body, report, report_len, REPORT_MAX_BODY);

    au_buf_free(&g_rpt.resp);
    au_buf_init(&g_rpt.resp);
    g_rpt.status = 0;
    g_rpt.pending_done = false;
    g_rpt.pending_err = false;
    g_rpt.err_msg[0] = 0;
    g_rpt.phase = RPT_NONCE;

    AuHttpRequest rq;
    au_http_request_init(&rq, REPORT_NONCE_URL);
    rq.dest = AU_DEST_EMPTY;
    rq.mode = AU_MODE_NO_CORS;
    rq.no_cache = true;
    rq.omit_credentials = true;
    rq.allow_http_fallback = false;
    rq.total_timeout_ms = 15000;
    au_headers_set(&rq.headers, "User-Agent", AU_DEFAULT_USER_AGENT);
    au_headers_add(&rq.headers, "Accept", "application/json");

    AuHttpCallbacks cb;
    memset(&cb, 0, sizeof cb);
    cb.response = cb_response;
    cb.data = cb_data;
    cb.done = cb_done;

    g_rpt.xfer = au_http_start(net, &rq, &cb);
    au_http_request_free(&rq);
    if (!g_rpt.xfer) {
        g_rpt.phase = RPT_IDLE;
        clear_payload();
        show_err("Could not connect to os94ever.arph.org.");
    }
}

bool mac_github_busy(void)
{
    return g_rpt.phase != RPT_IDLE;
}

void mac_github_idle(void)
{
    if (g_rpt.pending_err) {
        char msg[192];
        snprintf(msg, sizeof msg, "%s", g_rpt.err_msg);
        g_rpt.pending_err = false;
        g_rpt.phase = RPT_IDLE;
        clear_payload();
        au_buf_free(&g_rpt.resp);
        au_buf_init(&g_rpt.resp);
        show_err(msg);
        return;
    }
    if (!g_rpt.pending_done)
        return;
    g_rpt.pending_done = false;

    const char *js = g_rpt.resp.data ? g_rpt.resp.data : "";
    size_t jlen = g_rpt.resp.len;

    if (g_rpt.phase == RPT_NONCE) {
        if (g_rpt.status == 200) {
            char nonce[64], sig[128];
            long ts = 0, bits = 12;
            if (json_extract_str(js, jlen, "nonce", nonce, sizeof nonce) &&
                json_extract_str(js, jlen, "sig", sig, sizeof sig) &&
                json_extract_long(js, jlen, "ts", &ts)) {
                (void)json_extract_long(js, jlen, "bits", &bits);
                unsigned long pow_val = solve_pow(nonce, (int)bits);
                start_post_with_nonce(nonce, ts, sig, pow_val);
                return;
            }
        }
        char api_err[128] = "";
        json_extract_str(js, jlen, "error", api_err, sizeof api_err);
        g_rpt.phase = RPT_IDLE;
        clear_payload();
        au_buf_free(&g_rpt.resp);
        au_buf_init(&g_rpt.resp);
        char msg[220];
        if (api_err[0])
            snprintf(msg, sizeof msg, "OS94Ever rejected report handshake (HTTP %d): %s", g_rpt.status, api_err);
        else
            snprintf(msg, sizeof msg, "OS94Ever report handshake failed (HTTP %d).", g_rpt.status);
        show_err(msg);
        return;
    }

    if (g_rpt.phase == RPT_POST) {
        g_rpt.phase = RPT_IDLE;
        clear_payload();
        if (g_rpt.status == 201 || g_rpt.status == 200) {
            char rpt_id[64];
            if (json_extract_str(js, jlen, "id", rpt_id, sizeof rpt_id)) {
                mac_put_scrap(rpt_id, strlen(rpt_id));
                char msg[256];
                snprintf(msg, sizeof msg,
                         "Debug report uploaded & compressed on os94ever.arph.org.\r\rReference ID: %s\r(Copied to "
                         "clipboard.)",
                         rpt_id);
                show_note("Report Sent", msg);
            } else {
                show_note("Report Sent", "Debug report uploaded to os94ever.arph.org.");
            }
        } else {
            char api_err[128] = "";
            json_extract_str(js, jlen, "error", api_err, sizeof api_err);
            char msg[220];
            if (api_err[0])
                snprintf(msg, sizeof msg, "OS94Ever rejected report (HTTP %d): %s", g_rpt.status, api_err);
            else
                snprintf(msg, sizeof msg, "OS94Ever rejected report (HTTP %d).", g_rpt.status);
            show_err(msg);
        }
        au_buf_free(&g_rpt.resp);
        au_buf_init(&g_rpt.resp);
    }
}
