/* Direct GitHub Issues REST API uploader for Mac OS 9. See github_mac.h. */
#include "github_mac.h"

#include "browser/credits.h"
#include "mac.h"
#include "net/headers.h"
#include "net/net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GITHUB_API_ISSUES_URL "https://api.github.com/repos/Destiouj/milla-stream/issues"
#define GITHUB_MAX_BODY       64000u /* safely under GitHub's 65,536-char issue limit */

typedef struct GhPost {
    bool active;
    AuHttpTransfer *xfer;
    int status;
    AuBuf resp;
    bool pending_done;
    bool pending_err;
    char err_msg[192];
} GhPost;

static GhPost g_gh;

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

static bool option_key_down(void)
{
    uint8_t k[16];
    GetKeys(k);
    return (k[7] & 0x04) != 0; /* virtual key code 0x3A (Option) */
}

static void show_err(const char *msg)
{
    Str255 p;
    mac_pstr(msg ? msg : "Could not post GitHub issue.", p);
    ParamText(p, (ConstStringPtr) "\p", (ConstStringPtr) "\p", (ConstStringPtr) "\p");
    InitCursor();
    StopAlert(132, NULL);
}

static void show_note(const char *title, const char *body)
{
    Str255 pt, pb;
    mac_pstr(title ? title : "GitHub Issue", pt);
    mac_pstr(body ? body : "", pb);
    ParamText(pt, pb, (ConstStringPtr) "\p", (ConstStringPtr) "\p");
    InitCursor();
    NoteAlert(137, NULL);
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

/* Extracts a simple JSON string field value (e.g. "html_url" or "message"). */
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

static void cb_response(void *ctx, AuHttpTransfer *t, const AuHttpResponse *r)
{
    (void)ctx;
    if (t != g_gh.xfer)
        return;
    g_gh.status = r->status;
}

static void cb_data(void *ctx, AuHttpTransfer *t, const void *data, size_t len)
{
    (void)ctx;
    if (t != g_gh.xfer)
        return;
    if (g_gh.resp.len < 65536u) {
        size_t take = len;
        if (g_gh.resp.len + take > 65536u)
            take = 65536u - g_gh.resp.len;
        au_buf_append(&g_gh.resp, data, take);
    }
}

static void cb_done(void *ctx, AuHttpTransfer *t, AuNetError err)
{
    (void)ctx;
    if (t != g_gh.xfer)
        return;
    g_gh.xfer = NULL;
    g_gh.active = false;
    if (err != AU_NET_OK) {
        snprintf(g_gh.err_msg, sizeof g_gh.err_msg, "Network error posting to GitHub: %s", au_net_error_name(err));
        g_gh.pending_err = true;
        return;
    }
    g_gh.pending_done = true;
}

void mac_github_post_issue(const char *suggested_title, const char *report, size_t report_len)
{
    if (!report || report_len == 0) {
        show_err("There is no report text to upload.");
        return;
    }
    if (g_gh.active) {
        show_note("GitHub Upload In Progress", "Milla is already posting a report to Destiouj/milla-stream.");
        return;
    }
    AuNet *net = g_app ? au_app_net(g_app) : NULL;
    if (!net) {
        show_err("Network stack is not available.");
        return;
    }

    /* 1. Ensure a GitHub Personal Access Token is configured (hold Option to change). */
    const char *saved_tok = (g_browser && g_browser->prefs.github_token) ? g_browser->prefs.github_token : "";
    bool ask_tok = (!saved_tok[0] || option_key_down());
    if (ask_tok) {
        char *tok = prompt_line("GitHub token (api.github.com needs a PAT once; Cancel to use Open in Browser):", saved_tok);
        if (!tok)
            return;
        /* Trim surrounding whitespace */
        char *s = tok;
        while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')
            s++;
        size_t sl = strlen(s);
        while (sl > 0 && (s[sl - 1] == ' ' || s[sl - 1] == '\t' || s[sl - 1] == '\r' || s[sl - 1] == '\n'))
            sl--;
        s[sl] = 0;
        if (!sl) {
            au_free(tok);
            return;
        }
        au_prefs_set_str(&g_browser->prefs.github_token, s);
        g_browser->prefs_gen++;
        au_free(tok);
        saved_tok = g_browser->prefs.github_token;
    }

    /* 2. Ask for the issue title. */
    char def_title[160];
    if (suggested_title && suggested_title[0])
        snprintf(def_title, sizeof def_title, "%s", suggested_title);
    else
        snprintf(def_title, sizeof def_title, "Milla %s problem report", AU_VERSION);
    char *title = prompt_line("GitHub issue title (Destiouj/milla-stream):", def_title);
    if (!title)
        return;
    if (!title[0]) {
        au_free(title);
        title = au_strndup(def_title, strlen(def_title));
    }

    /* 3. Optional one-line description of what happened. */
    char *note = prompt_line("Short description (optional, OK to skip):", "");
    if (!note) {
        au_free(title);
        return;
    }

    /* 4. Assemble full report body (capped cleanly under GitHub's 65,536-char limit). */
    AuBuf body;
    au_buf_init(&body);
    if (note[0]) {
        au_buf_puts(&body, "## Summary\n\n");
        au_buf_puts(&body, note);
        au_buf_puts(&body, "\n\n");
    }
    size_t max_rep = GITHUB_MAX_BODY > body.len + 128u ? GITHUB_MAX_BODY - body.len - 128u : 0;
    if (report_len <= max_rep) {
        au_buf_append(&body, report, report_len);
    } else {
        au_buf_append(&body, report, max_rep);
        au_buf_puts(&body, "\n```\n\n*(Report truncated to fit GitHub's 65,536-character issue limit.)*\n");
    }

    /* 5. Build JSON {"title":"...","body":"..."}. */
    AuBuf json;
    au_buf_init(&json);
    au_buf_puts(&json, "{\"title\":");
    json_append_escaped(&json, title, strlen(title));
    au_buf_puts(&json, ",\"body\":");
    json_append_escaped(&json, body.data ? body.data : "", body.len);
    au_buf_putc(&json, '}');
    au_buf_free(&body);
    au_free(title);
    au_free(note);

    /* 6. POST directly to GitHub REST API (zero React, zero stylesheets!). */
    au_buf_free(&g_gh.resp);
    au_buf_init(&g_gh.resp);
    g_gh.status = 0;
    g_gh.pending_done = false;
    g_gh.pending_err = false;
    g_gh.err_msg[0] = 0;

    AuHttpRequest rq;
    au_http_request_init(&rq, GITHUB_API_ISSUES_URL);
    rq.method = "POST";
    rq.dest = AU_DEST_EMPTY;
    rq.mode = AU_MODE_NO_CORS;
    rq.no_cache = true;
    rq.omit_credentials = true;
    rq.total_timeout_ms = 30000;

    AuBuf auth;
    au_buf_init(&auth);
    au_buf_puts(&auth, "Bearer ");
    au_buf_puts(&auth, saved_tok);
    au_headers_add(&rq.headers, "Authorization", au_buf_cstr(&auth));
    au_buf_free(&auth);
    au_headers_add(&rq.headers, "Accept", "application/vnd.github+json");
    au_headers_add(&rq.headers, "X-GitHub-Api-Version", "2022-11-28");
    rq.body = au_body_from_bytes(json.data, json.len, "application/json");
    au_buf_free(&json);

    AuHttpCallbacks cb;
    memset(&cb, 0, sizeof cb);
    cb.response = cb_response;
    cb.data = cb_data;
    cb.done = cb_done;

    g_gh.active = true;
    g_gh.xfer = au_http_start(net, &rq, &cb);
    au_http_request_free(&rq);
    if (!g_gh.xfer) {
        g_gh.active = false;
        show_err("Could not start HTTPS request to api.github.com.");
    }
}

bool mac_github_busy(void)
{
    return g_gh.active;
}

void mac_github_idle(void)
{
    if (g_gh.pending_err) {
        char msg[192];
        snprintf(msg, sizeof msg, "%s", g_gh.err_msg);
        g_gh.pending_err = false;
        au_buf_free(&g_gh.resp);
        au_buf_init(&g_gh.resp);
        show_err(msg);
        return;
    }
    if (g_gh.pending_done) {
        g_gh.pending_done = false;
        const char *js = g_gh.resp.data ? g_gh.resp.data : "";
        size_t jlen = g_gh.resp.len;
        if (g_gh.status == 201) {
            char url[256];
            if (json_extract_str(js, jlen, "html_url", url, sizeof url)) {
                mac_put_scrap(url, strlen(url));
                char msg[384];
                snprintf(msg, sizeof msg,
                         "Uploaded full report to Destiouj/milla-stream:\r%s\r\r(Link copied to clipboard. Hold Option "
                         "while clicking Post to GitHub to change your token.)",
                         url);
                show_note("GitHub Issue Created", msg);
            } else {
                show_note("GitHub Issue Created", "Full report was uploaded to Destiouj/milla-stream.");
            }
        } else {
            char api_msg[128];
            api_msg[0] = 0;
            json_extract_str(js, jlen, "message", api_msg, sizeof api_msg);
            if ((g_gh.status == 401 || g_gh.status == 403) && g_browser) {
                /* Clear invalid/expired token so next attempt prompts for a new one. */
                au_prefs_set_str(&g_browser->prefs.github_token, "");
                g_browser->prefs_gen++;
            }
            char msg[220];
            if (api_msg[0])
                snprintf(msg, sizeof msg, "GitHub rejected the issue (HTTP %d): %s", g_gh.status, api_msg);
            else
                snprintf(msg, sizeof msg, "GitHub rejected the issue (HTTP %d).", g_gh.status);
            show_err(msg);
        }
        au_buf_free(&g_gh.resp);
        au_buf_init(&g_gh.resp);
    }
}
