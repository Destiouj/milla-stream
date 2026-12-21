/* Native Mac OS 9 in-app updater and build switcher. See updater_mac.h. */
#include "updater_mac.h"

#include "browser/credits.h"
#include "browser/pq_sign.h"
#include "core/hash.h"
#include "mac.h"
#include "net/net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Strictly HTTPS + Post-Quantum (SLH-DSA-SHA2-128s) signed build list.
 * Hosted directly on GitHub Releases so every CI build is 100% automatic
 * with zero manual portal sync; Milla verifies key-start, key-end, SLH-DSA
 * signature, anti-rollback seq, and SHA-256 on every download. */
#define UPDATER_MANIFEST_URL "https://github.com/Destiouj/milla-stream/releases/latest/download/signed-updates.txt"
#define UPDATER_MAX_BUILDS   24
#define UPDATER_POPUP_MENU   164

typedef struct UpBuild {
    char version[32];
    char sha[16];
    char date[16];
    uint32_t size;
    uint8_t sha256[32];
    bool has_sha256;
    char url[256];
    char notes[256];
} UpBuild;

typedef enum {
    UP_IDLE = 0,
    UP_CHECKING,
    UP_DOWNLOADING
} UpState;

typedef struct Updater {
    UpState state;
    bool loaded_once;
    bool startup_prompt;
    bool cleanup_old_pending;
    int cleanup_old_tries;
    unsigned long cleanup_after_tick;

    /* Parsed manifest entries (newest first) */
    UpBuild builds[UPDATER_MAX_BUILDS];
    int nbuilds;

    /* Active HTTP transfer (manifest check or binary download) */
    AuHttpTransfer *xfer;
    AuBuf manifest_buf;

    /* Target build being installed */
    int target_idx;
    uint32_t dl_received;
    uint32_t dl_total;
    uint32_t dl_last_kb;
    AuSha256 dl_sha;

    /* Startup silent policy check + signed blacklist enforcement */
    bool startup_silent;
    bool blacklisted;
    bool pending_blacklist;
    char blacklist_reason[160];
    uint32_t manifest_seq;

    /* Streaming MacBinary II decoder state */
    int mb_phase; /* 0=hdr 1=data 2=dpad 3=rsrc 4=done */
    uint8_t mb_hdr[128];
    size_t mb_hdr_len;
    uint32_t mb_dlen;
    uint32_t mb_dpad;
    uint32_t mb_rlen;
    uint32_t mb_pos;
    uint32_t mb_df_written;
    uint32_t mb_rf_written;
    uint16_t mb_flags;
    FSSpec app_spec;
    FSSpec new_spec;
    short df_ref;
    short rf_ref;

    /* Deferred actions handled in mac_updater_idle() (never inside au_net_pump) */
    bool pending_prompt;
    bool pending_apply;
    bool pending_fail;
    char err_msg[160];

    /* Relaunch target triggered right before main() returns */
    bool relaunch_pending;
    FSSpec relaunch_spec;

    /* Status text shown in Preferences -> General */
    char status[128];
    unsigned long status_gen;

    /* Embedded Preferences -> General controls (NULL when Preferences closed) */
    WindowPtr prefs_win;
    ControlHandle prefs_pane;
    ControlHandle btn_check;
    ControlHandle lbl_status;
    ControlHandle lbl_switch;
    ControlHandle pop_builds;
    ControlHandle btn_install;
    unsigned long shown_gen;
    int shown_nbuilds;
    bool shown_busy;

    /* Standalone native download progress window */
    MacWin prog_mw;
    ControlHandle prog_root;
    ControlHandle prog_lbl;
    ControlHandle prog_bar;
    ControlHandle prog_cancel;
    unsigned long prog_shown_gen;
    short prog_shown_val;
} Updater;

static Updater g_up;

/* ---- Helpers ---- */

static uint16_t rd16_be(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t rd32_be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint16_t crc16_xmodem(const uint8_t *data, size_t len)
{
    uint16_t crc = 0;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)((uint16_t)data[i] << 8);
        for (int b = 0; b < 8; b++) {
            if (crc & 0x8000u)
                crc = (uint16_t)((crc << 1) ^ 0x1021u);
            else
                crc = (uint16_t)(crc << 1);
        }
    }
    return crc;
}

static void parse_semver(const char *s, int *maj, int *min, int *pat)
{
    *maj = *min = *pat = 0;
    if (!s)
        return;
    if (*s == 'v' || *s == 'V')
        s++;
    sscanf(s, "%d.%d.%d", maj, min, pat);
}

/* Returns >0 if a > b, <0 if a < b, 0 if equal. */
static int compare_ver(const char *a, const char *b)
{
    int a1, a2, a3, b1, b2, b3;
    parse_semver(a, &a1, &a2, &a3);
    parse_semver(b, &b1, &b2, &b3);
    if (a1 != b1)
        return a1 - b1;
    if (a2 != b2)
        return a2 - b2;
    return a3 - b3;
}

static bool get_running_app_spec(FSSpec *out)
{
    ProcessSerialNumber psn;
    if (GetCurrentProcess(&psn) != noErr)
        return false;
    ProcessInfoRec info;
    memset(&info, 0, sizeof info);
    info.processInfoLength = sizeof info;
    info.processAppSpec = out;
    return GetProcessInformation(&psn, &info) == noErr;
}

static void set_status_text(const char *msg)
{
    snprintf(g_up.status, sizeof g_up.status, "%s", msg ? msg : "");
    g_up.status_gen++;
}

static void show_err_alert(const char *msg)
{
    Str255 p;
    mac_pstr(msg ? msg : "Update failed.", p);
    ParamText(p, (ConstStringPtr) "\p", (ConstStringPtr) "\p", (ConstStringPtr) "\p");
    InitCursor();
    StopAlert(132, NULL);
}

static void close_staging_files(bool delete_new)
{
    if (g_up.df_ref) {
        FSClose(g_up.df_ref);
        g_up.df_ref = 0;
    }
    if (g_up.rf_ref) {
        FSClose(g_up.rf_ref);
        g_up.rf_ref = 0;
    }
    if (delete_new && g_up.new_spec.name[0]) {
        FSpDelete(&g_up.new_spec);
        g_up.new_spec.name[0] = 0;
    }
}

static void cancel_active_transfer(void)
{
    if (g_up.xfer) {
        au_http_cancel(g_up.xfer);
        g_up.xfer = NULL;
    }
    au_buf_free(&g_up.manifest_buf);
    au_buf_init(&g_up.manifest_buf);
    close_staging_files(true);
    g_up.state = UP_IDLE;
    g_up.pending_prompt = false;
    g_up.pending_apply = false;
    g_up.pending_fail = false;
}

static bool is_https_url(const char *u)
{
    return u && strlen(u) >= 8 && au_ieq(u, 8, "https://", 8);
}

/* ---- Signed Build List parser (verified by SLH-DSA-SHA2-128s first!) ---- */

static void decode_notes(const char *src, char *dst, size_t cap)
{
    size_t i = 0;
    while (*src && i + 1 < cap) {
        if (src[0] == '\\' && src[1] == 'n') {
            dst[i++] = '\r';
            src += 2;
        } else {
            dst[i++] = *src++;
        }
    }
    dst[i] = 0;
}

static bool parse_verified_manifest(const char *text, size_t len, char *err_buf, size_t err_cap)
{
    UpBuild tmp_builds[UPDATER_MAX_BUILDS];
    int ntmp = 0;
    uint32_t seq = 0;
    bool is_denied = false;
    char deny_reason[160] = "";

    size_t pos = 0;
    while (pos < len) {
        size_t eol = pos;
        while (eol < len && text[eol] != '\n' && text[eol] != '\r')
            eol++;
        size_t llen = eol - pos;
        if (llen > 0) {
            char line[640];
            if (llen >= sizeof line)
                llen = sizeof(line) - 1;
            memcpy(line, text + pos, llen);
            line[llen] = 0;

            if (strncmp(line, "seq|", 4) == 0) {
                seq = (uint32_t)strtoul(line + 4, NULL, 10);
            } else if (strncmp(line, "allow|", 6) == 0 && ntmp < UPDATER_MAX_BUILDS) {
                /* allow|ver|sha|date|size|sha256_hex|https_url|notes */
                char *f[7];
                char *p = line + 6;
                bool ok = true;
                for (int i = 0; i < 6; i++) {
                    f[i] = p;
                    char *bar = strchr(p, '|');
                    if (!bar) {
                        ok = false;
                        break;
                    }
                    *bar = 0;
                    p = bar + 1;
                }
                f[6] = p; /* notes (may be empty) */
                if (ok && f[0][0] && is_https_url(f[5])) {
                    uint8_t digest[32];
                    if (au_pq_hex_to_bytes32(f[4], digest)) {
                        UpBuild *b = &tmp_builds[ntmp++];
                        memset(b, 0, sizeof *b);
                        snprintf(b->version, sizeof b->version, "%s", f[0]);
                        snprintf(b->sha, sizeof b->sha, "%s", f[1]);
                        snprintf(b->date, sizeof b->date, "%s", f[2]);
                        b->size = (uint32_t)strtoul(f[3], NULL, 10);
                        memcpy(b->sha256, digest, 32);
                        b->has_sha256 = true;
                        snprintf(b->url, sizeof b->url, "%s", f[5]);
                        if (f[6][0])
                            decode_notes(f[6], b->notes, sizeof b->notes);
                    }
                }
            } else if (strncmp(line, "deny|", 5) == 0) {
                char *ver = line + 5;
                char *bar = strchr(ver, '|');
                const char *reason = "This build has been revoked.";
                if (bar) {
                    *bar = 0;
                    if (bar[1])
                        reason = bar + 1;
                }
                if (strcmp(ver, AU_VERSION) == 0) {
                    is_denied = true;
                    snprintf(deny_reason, sizeof deny_reason, "%s", reason);
                }
            }
        }
        pos = eol;
        while (pos < len && (text[pos] == '\n' || text[pos] == '\r'))
            pos++;
    }

    if (seq == 0) {
        snprintf(err_buf, err_cap, "Signed build list missing sequence number.");
        return false;
    }
    if (g_browser && seq < (uint32_t)g_browser->prefs.updates_min_seq) {
        snprintf(err_buf, err_cap, "Rejected outdated build list (rollback seq %lu < %d).",
                 (unsigned long)seq, g_browser->prefs.updates_min_seq);
        return false;
    }
    if (g_browser && (int)seq > g_browser->prefs.updates_min_seq)
        g_browser->prefs.updates_min_seq = (int)seq;

    g_up.manifest_seq = seq;
    g_up.nbuilds = ntmp;
    if (ntmp > 0)
        memcpy(g_up.builds, tmp_builds, (size_t)ntmp * sizeof(UpBuild));
    g_up.loaded_once = true;

    if (is_denied) {
        g_up.blacklisted = true;
        g_up.pending_blacklist = true;
        snprintf(g_up.blacklist_reason, sizeof g_up.blacklist_reason, "%s", deny_reason);
    }
    return true;
}

/* ---- Manifest HTTPS fetch ---- */

static void man_cb_response(void *ctx, AuHttpTransfer *t, const AuHttpResponse *r)
{
    (void)ctx;
    if (t != g_up.xfer)
        return;
    if (r->url && !is_https_url(r->url)) {
        snprintf(g_up.err_msg, sizeof g_up.err_msg, "Refused non-HTTPS redirect for update list.");
        g_up.pending_fail = true;
        au_http_cancel(t);
        g_up.xfer = NULL;
        return;
    }
    if (r->status < 200 || r->status >= 300) {
        snprintf(g_up.err_msg, sizeof g_up.err_msg, "Update check failed (HTTP %d).", r->status);
        g_up.pending_fail = true;
        au_http_cancel(t);
        g_up.xfer = NULL;
    }
}

static void man_cb_data(void *ctx, AuHttpTransfer *t, const void *data, size_t len)
{
    (void)ctx;
    if (t != g_up.xfer || g_up.pending_fail)
        return;
    if (g_up.manifest_buf.len + len > 65536u) {
        snprintf(g_up.err_msg, sizeof g_up.err_msg, "Signed build list too large.");
        g_up.pending_fail = true;
        au_http_cancel(t);
        g_up.xfer = NULL;
        return;
    }
    au_buf_append(&g_up.manifest_buf, data, len);
}

static void man_cb_done(void *ctx, AuHttpTransfer *t, AuNetError err)
{
    (void)ctx;
    if (t != g_up.xfer)
        return;
    g_up.xfer = NULL;
    g_up.state = UP_IDLE;
    if (g_up.pending_fail)
        return;

    if (err != AU_NET_OK) {
        if (!g_up.startup_silent) {
            snprintf(g_up.status, sizeof g_up.status, "Check failed: %s", au_net_error_name(err));
            g_up.status_gen++;
        } else {
            snprintf(g_up.status, sizeof g_up.status, "Version %s (offline)", AU_VERSION);
            g_up.status_gen++;
        }
        au_buf_free(&g_up.manifest_buf);
        au_buf_init(&g_up.manifest_buf);
        return;
    }

    char *verified_body = NULL;
    size_t verified_len = 0;
    char verr[160] = "";
    bool sig_ok = au_pq_verify_signed_list(g_up.manifest_buf.data ? g_up.manifest_buf.data : "",
                                           g_up.manifest_buf.len, AU_MILLA_PQ_PUBKEY,
                                           &verified_body, &verified_len, verr, sizeof verr);
    au_buf_free(&g_up.manifest_buf);
    au_buf_init(&g_up.manifest_buf);

    if (!sig_ok) {
        snprintf(g_up.err_msg, sizeof g_up.err_msg, "%s", verr[0] ? verr : "PQ signature verification failed.");
        set_status_text(g_up.err_msg);
        if (!g_up.startup_silent)
            g_up.pending_fail = true;
        return;
    }

    bool parse_ok = parse_verified_manifest(verified_body, verified_len, verr, sizeof verr);
    au_free(verified_body);
    if (!parse_ok) {
        snprintf(g_up.err_msg, sizeof g_up.err_msg, "%s", verr[0] ? verr : "Invalid signed build list.");
        set_status_text(g_up.err_msg);
        if (!g_up.startup_silent)
            g_up.pending_fail = true;
        return;
    }

    if (g_up.blacklisted) {
        set_status_text("This Milla build is blacklisted!");
        return;
    }

    if (g_up.nbuilds == 0) {
        set_status_text("No approved builds in signed list.");
        return;
    }

    if (compare_ver(g_up.builds[0].version, AU_VERSION) > 0) {
        char msg[128];
        snprintf(msg, sizeof msg, "Verified update %s available (current: %s)", g_up.builds[0].version, AU_VERSION);
        set_status_text(msg);
        if (g_up.startup_prompt)
            g_up.pending_prompt = true;
    } else {
        char msg[128];
        snprintf(msg, sizeof msg, "Milla %s is up to date (PQ verified)", AU_VERSION);
        set_status_text(msg);
    }
}

static void start_manifest_check(bool prompt_on_newer, bool silent)
{
    if (g_up.state != UP_IDLE)
        return;
    AuNet *net = g_app ? au_app_net(g_app) : NULL;
    if (!net) {
        set_status_text("Network not ready.");
        return;
    }

    g_up.state = UP_CHECKING;
    g_up.startup_prompt = prompt_on_newer;
    g_up.startup_silent = silent;
    g_up.pending_prompt = false;
    g_up.pending_fail = false;
    g_up.err_msg[0] = 0;
    au_buf_free(&g_up.manifest_buf);
    au_buf_init(&g_up.manifest_buf);
    set_status_text("Verifying PQ signed build list...");

    AuHttpRequest rq;
    au_http_request_init(&rq, UPDATER_MANIFEST_URL);
    rq.dest = AU_DEST_EMPTY;
    rq.mode = AU_MODE_NO_CORS;
    rq.no_cache = true;
    rq.allow_http_fallback = false;
    rq.total_timeout_ms = 20000;

    AuHttpCallbacks cb;
    memset(&cb, 0, sizeof cb);
    cb.response = man_cb_response;
    cb.data = man_cb_data;
    cb.done = man_cb_done;

    g_up.xfer = au_http_start(net, &rq, &cb);
    au_http_request_free(&rq);
    if (!g_up.xfer) {
        g_up.state = UP_IDLE;
        set_status_text("Could not start update check.");
    }
}

/* ---- Streaming MacBinary II download & binary replacement ---- */

static bool begin_staging_file(void)
{
    if (!get_running_app_spec(&g_up.app_spec)) {
        snprintf(g_up.err_msg, sizeof g_up.err_msg, "Could not locate the running Milla application.");
        return false;
    }
    OSErr err = FSMakeFSSpec(g_up.app_spec.vRefNum, g_up.app_spec.parID, (ConstStr255Param) "\pMilla.new",
                             &g_up.new_spec);
    if (err == noErr)
        FSpDelete(&g_up.new_spec);
    else if (err != fnfErr) {
        snprintf(g_up.err_msg, sizeof g_up.err_msg, "Could not prepare Milla.new (error %d).", (int)err);
        return false;
    }
    err = FSpCreate(&g_up.new_spec, 'AURA', 'APPL', smSystemScript);
    if (err != noErr) {
        snprintf(g_up.err_msg, sizeof g_up.err_msg, "Could not create Milla.new in Milla's folder (error %d).",
                 (int)err);
        g_up.new_spec.name[0] = 0;
        return false;
    }
    err = FSpOpenDF(&g_up.new_spec, fsRdWrPerm, &g_up.df_ref);
    if (err != noErr) {
        close_staging_files(true);
        snprintf(g_up.err_msg, sizeof g_up.err_msg, "Could not open Milla.new data fork (error %d).", (int)err);
        return false;
    }
    err = FSpOpenRF(&g_up.new_spec, fsRdWrPerm, &g_up.rf_ref);
    if (err != noErr) {
        close_staging_files(true);
        snprintf(g_up.err_msg, sizeof g_up.err_msg, "Could not open Milla.new resource fork (error %d).", (int)err);
        return false;
    }
    return true;
}

static bool feed_macbinary(const uint8_t *data, size_t len)
{
    size_t i = 0;
    while (i < len) {
        if (g_up.mb_phase == 0) {
            size_t need = 128u - g_up.mb_hdr_len;
            size_t take = (len - i) < need ? (len - i) : need;
            memcpy(g_up.mb_hdr + g_up.mb_hdr_len, data + i, take);
            g_up.mb_hdr_len += take;
            i += take;
            if (g_up.mb_hdr_len < 128u)
                continue;

            const uint8_t *h = g_up.mb_hdr;
            uint16_t got_crc = rd16_be(h + 124);
            uint16_t exp_crc = crc16_xmodem(h, 124);
            if (h[0] != 0 || h[74] != 0 || h[1] < 1 || h[1] > 63 || got_crc != exp_crc) {
                snprintf(g_up.err_msg, sizeof g_up.err_msg, "Downloaded binary failed MacBinary II CRC check.");
                return false;
            }
            if (memcmp(h + 65, "APPL", 4) != 0 || memcmp(h + 69, "AURA", 4) != 0) {
                snprintf(g_up.err_msg, sizeof g_up.err_msg, "Downloaded file is not a valid Milla application.");
                return false;
            }
            g_up.mb_dlen = rd32_be(h + 83);
            g_up.mb_rlen = rd32_be(h + 87);
            g_up.mb_dpad = ((g_up.mb_dlen + 127u) / 128u) * 128u;
            g_up.mb_flags = (uint16_t)(((uint16_t)h[73] << 8) | h[101]);
            if (g_up.mb_dlen < 65536u || g_up.mb_rlen < 256u) {
                snprintf(g_up.err_msg, sizeof g_up.err_msg, "Downloaded binary has invalid fork lengths.");
                return false;
            }
            if (!begin_staging_file())
                return false;
            g_up.mb_pos = 0;
            g_up.mb_df_written = 0;
            g_up.mb_rf_written = 0;
            g_up.mb_phase = 1;
        } else if (g_up.mb_phase == 1) {
            uint32_t rem = g_up.mb_dlen - g_up.mb_pos;
            size_t take = (len - i) < (size_t)rem ? (len - i) : (size_t)rem;
            long cnt = (long)take;
            OSErr err = FSWrite(g_up.df_ref, &cnt, data + i);
            if (err != noErr || cnt != (long)take) {
                snprintf(g_up.err_msg, sizeof g_up.err_msg, "Disk write error (%d) writing data fork.", (int)err);
                return false;
            }
            g_up.mb_pos += (uint32_t)take;
            g_up.mb_df_written += (uint32_t)take;
            i += take;
            if (g_up.mb_pos >= g_up.mb_dlen)
                g_up.mb_phase = (g_up.mb_dpad > g_up.mb_dlen) ? 2 : 3;
        } else if (g_up.mb_phase == 2) {
            uint32_t rem = g_up.mb_dpad - g_up.mb_pos;
            size_t take = (len - i) < (size_t)rem ? (len - i) : (size_t)rem;
            g_up.mb_pos += (uint32_t)take;
            i += take;
            if (g_up.mb_pos >= g_up.mb_dpad) {
                g_up.mb_pos = 0;
                g_up.mb_phase = 3;
            }
        } else if (g_up.mb_phase == 3) {
            uint32_t rem = g_up.mb_rlen - g_up.mb_pos;
            size_t take = (len - i) < (size_t)rem ? (len - i) : (size_t)rem;
            long cnt = (long)take;
            OSErr err = FSWrite(g_up.rf_ref, &cnt, data + i);
            if (err != noErr || cnt != (long)take) {
                snprintf(g_up.err_msg, sizeof g_up.err_msg, "Disk write error (%d) writing resource fork.", (int)err);
                return false;
            }
            g_up.mb_pos += (uint32_t)take;
            g_up.mb_rf_written += (uint32_t)take;
            i += take;
            if (g_up.mb_pos >= g_up.mb_rlen)
                g_up.mb_phase = 4;
        } else {
            /* Trailing MacBinary block padding */
            i = len;
        }
    }
    return true;
}

static void dl_cb_response(void *ctx, AuHttpTransfer *t, const AuHttpResponse *r)
{
    (void)ctx;
    if (t != g_up.xfer)
        return;
    if (r->url && !is_https_url(r->url)) {
        snprintf(g_up.err_msg, sizeof g_up.err_msg, "Refused non-HTTPS redirect for update download.");
        g_up.pending_fail = true;
        au_http_cancel(t);
        g_up.xfer = NULL;
        return;
    }
    if (r->status < 200 || r->status >= 300) {
        snprintf(g_up.err_msg, sizeof g_up.err_msg, "Download failed (HTTP %d).", r->status);
        g_up.pending_fail = true;
        au_http_cancel(t);
        g_up.xfer = NULL;
        return;
    }
    if (r->content_length > 0)
        g_up.dl_total = (uint32_t)r->content_length;
}

static void dl_cb_data(void *ctx, AuHttpTransfer *t, const void *data, size_t len)
{
    (void)ctx;
    if (t != g_up.xfer || g_up.pending_fail || g_up.pending_apply)
        return;
    au_sha256_update(&g_up.dl_sha, data, len);
    if (!feed_macbinary((const uint8_t *)data, len)) {
        g_up.pending_fail = true;
        au_http_cancel(t);
        g_up.xfer = NULL;
        return;
    }
    g_up.dl_received += (uint32_t)len;
    uint32_t kb = g_up.dl_received / 1024u;
    if (kb >= g_up.dl_last_kb + 32u || g_up.dl_last_kb == 0) {
        g_up.dl_last_kb = kb;
        const char *ver = (g_up.target_idx >= 0 && g_up.target_idx < g_up.nbuilds)
                              ? g_up.builds[g_up.target_idx].version
                              : "";
        char msg[128];
        if (g_up.dl_total > 0) {
            unsigned long tot_kb = (unsigned long)(g_up.dl_total / 1024u);
            unsigned long pct = (unsigned long)(((uint64_t)g_up.dl_received * 100ull) / g_up.dl_total);
            if (pct > 100ul) pct = 100ul;
            snprintf(msg, sizeof msg, "Downloading Milla %s: %lu / %lu KB (%lu%%)",
                     ver, (unsigned long)kb, tot_kb, pct);
        } else {
            snprintf(msg, sizeof msg, "Downloading Milla %s: %lu KB...", ver, (unsigned long)kb);
        }
        set_status_text(msg);
    }
}

static void dl_cb_done(void *ctx, AuHttpTransfer *t, AuNetError err)
{
    (void)ctx;
    if (t != g_up.xfer)
        return;
    g_up.xfer = NULL;
    if (g_up.pending_fail)
        return;
    if (err != AU_NET_OK) {
        snprintf(g_up.err_msg, sizeof g_up.err_msg, "Download interrupted: %s", au_net_error_name(err));
        g_up.pending_fail = true;
        return;
    }
    if (g_up.mb_phase < 4 || g_up.mb_df_written != g_up.mb_dlen || g_up.mb_rf_written != g_up.mb_rlen) {
        snprintf(g_up.err_msg, sizeof g_up.err_msg, "Downloaded binary was truncated.");
        g_up.pending_fail = true;
        return;
    }
    if (g_up.target_idx < 0 || g_up.target_idx >= g_up.nbuilds || !g_up.builds[g_up.target_idx].has_sha256) {
        snprintf(g_up.err_msg, sizeof g_up.err_msg, "Missing signed SHA-256 hash for target build.");
        g_up.pending_fail = true;
        return;
    }
    uint8_t got_sha[32];
    au_sha256_out(&g_up.dl_sha, got_sha);
    uint8_t diff = 0;
    for (int i = 0; i < 32; i++)
        diff |= (uint8_t)(got_sha[i] ^ g_up.builds[g_up.target_idx].sha256[i]);
    if (diff != 0) {
        snprintf(g_up.err_msg, sizeof g_up.err_msg, "Binary SHA-256 mismatch! Update rejected.");
        g_up.pending_fail = true;
        return;
    }
    g_up.pending_apply = true;
}

static void set_ctl_static(ControlHandle c, const char *utf8);
static ControlHandle make_ctl(WindowPtr win, ControlHandle pane, short proc, short x, short y, short w, short h,
                              const char *title, short val, short min, short max);

static void close_progress_win(void)
{
    if (!g_up.prog_mw.win)
        return;
    WindowPtr w = g_up.prog_mw.win;
    memset(&g_up.prog_mw, 0, sizeof g_up.prog_mw);
    g_up.prog_root = NULL;
    g_up.prog_lbl = NULL;
    g_up.prog_bar = NULL;
    g_up.prog_cancel = NULL;
    DisposeWindow(w);
}

static void prog_update(MacWin *mw)
{
    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)mw->win);
    BeginUpdate(mw->win);
    Rect r;
    GetWindowPortBounds(mw->win, &r);
    EraseRect(&r);
    DrawControls(mw->win);
    EndUpdate(mw->win);
    SetPort(saved);
}

static void prog_activate(MacWin *mw, bool on)
{
    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)mw->win);
    if (g_up.prog_root) {
        if (on)
            ActivateControl(g_up.prog_root);
        else
            DeactivateControl(g_up.prog_root);
    }
    SetPort(saved);
}

static void prog_click(MacWin *mw, EventRecord *ev)
{
    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)mw->win);
    Point pt = ev->where;
    GlobalToLocal(&pt);
    short part = 0;
    ControlHandle c = FindControlUnderMouse(pt, mw->win, &part);
    if (c == g_up.prog_cancel && part) {
        if (HandleControlClick(c, pt, ev->modifiers, NULL)) {
            cancel_active_transfer();
            set_status_text("Download cancelled.");
            close_progress_win();
        }
    }
    SetPort(saved);
}

static void prog_close(MacWin *mw)
{
    (void)mw;
    cancel_active_transfer();
    set_status_text("Download cancelled.");
    close_progress_win();
}

static void open_progress_win(const char *ver)
{
    close_progress_win();
    Rect sr = qd.screenBits.bounds;
    short ww = 400, wh = 104;
    short left = (short)((sr.left + sr.right - ww) / 2);
    short top = (short)((sr.top + sr.bottom - wh) / 2);
    if (top < 44)
        top = 44;
    Rect wr;
    SetRect(&wr, left, top, (short)(left + ww), (short)(top + wh));
    Str255 wtitle;
    char title_buf[64];
    snprintf(title_buf, sizeof title_buf, "Updating Milla %s", ver ? ver : "");
    mac_pstr(title_buf, wtitle);

    WindowPtr w = NewCWindow(NULL, &wr, wtitle, true, noGrowDocProc, (WindowPtr)-1, true, 0);
    if (!w)
        return;

    memset(&g_up.prog_mw, 0, sizeof g_up.prog_mw);
    g_up.prog_mw.kind = WIN_UPDATER;
    g_up.prog_mw.win = w;
    g_up.prog_mw.update = prog_update;
    g_up.prog_mw.activate = prog_activate;
    g_up.prog_mw.click = prog_click;
    g_up.prog_mw.close = prog_close;
    SetWRefCon(w, (long)&g_up.prog_mw);

    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)w);
    SetThemeWindowBackground(w, kAuThemeBrushDialogBackgroundActive, true);
    CreateRootControl(w, &g_up.prog_root);

    g_up.prog_lbl = make_ctl(w, g_up.prog_root, kAuControlStaticTextProc, 16, 14, 368, 18, NULL, 0, 0, 0);
    set_ctl_static(g_up.prog_lbl, g_up.status);
    g_up.prog_bar = make_ctl(w, g_up.prog_root, kAuControlProgressBarProc, 16, 40, 368, 14, NULL, 0, 0, 1000);
    g_up.prog_cancel = make_ctl(w, g_up.prog_root, kAuControlPushButtonProc, 304, 68, 80, 20, "Cancel", 0, 0, 0);
    g_up.prog_shown_gen = g_up.status_gen;
    g_up.prog_shown_val = 0;

    DrawControls(w);
    SetPort(saved);
}

static void update_progress_win(void)
{
    if (!g_up.prog_mw.win)
        return;
    short val = 0;
    if (g_up.dl_total > 0) {
        uint64_t v = ((uint64_t)g_up.dl_received * 1000ull) / g_up.dl_total;
        val = (short)(v > 1000ull ? 1000 : v);
    }
    if (g_up.prog_shown_gen == g_up.status_gen && g_up.prog_shown_val == val)
        return;
    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)g_up.prog_mw.win);
    if (g_up.prog_lbl && g_up.prog_shown_gen != g_up.status_gen) {
        set_ctl_static(g_up.prog_lbl, g_up.status);
        Draw1Control(g_up.prog_lbl);
        g_up.prog_shown_gen = g_up.status_gen;
    }
    if (g_up.prog_bar && g_up.prog_shown_val != val) {
        SetControlValue(g_up.prog_bar, val);
        Draw1Control(g_up.prog_bar);
        g_up.prog_shown_val = val;
    }
    SetPort(saved);
}

static void start_install_build(int idx)
{
    if (idx < 0 || idx >= g_up.nbuilds)
        return;
    if (g_up.state != UP_IDLE)
        return;
    if (!g_up.builds[idx].has_sha256 || !is_https_url(g_up.builds[idx].url)) {
        show_err_alert("Refusing unsigned or non-HTTPS update entry.");
        return;
    }
    AuNet *net = g_app ? au_app_net(g_app) : NULL;
    if (!net) {
        show_err_alert("Network stack is not available.");
        return;
    }

    g_up.state = UP_DOWNLOADING;
    g_up.target_idx = idx;
    g_up.dl_received = 0;
    g_up.dl_total = g_up.builds[idx].size;
    g_up.dl_last_kb = 0;
    au_sha256_init(&g_up.dl_sha);
    g_up.mb_phase = 0;
    g_up.mb_hdr_len = 0;
    g_up.mb_dlen = g_up.mb_dpad = g_up.mb_rlen = g_up.mb_pos = 0;
    g_up.mb_df_written = g_up.mb_rf_written = 0;
    g_up.pending_apply = false;
    g_up.pending_fail = false;
    g_up.err_msg[0] = 0;
    g_up.new_spec.name[0] = 0;

    char msg[128];
    snprintf(msg, sizeof msg, "Downloading Milla %s (HTTPS)...", g_up.builds[idx].version);
    set_status_text(msg);
    open_progress_win(g_up.builds[idx].version);

    AuHttpRequest rq;
    au_http_request_init(&rq, g_up.builds[idx].url);
    rq.dest = AU_DEST_EMPTY;
    rq.mode = AU_MODE_NO_CORS;
    rq.no_cache = true;
    rq.allow_http_fallback = false;
    rq.total_timeout_ms = 5u * 60u * 1000u;

    AuHttpCallbacks cb;
    memset(&cb, 0, sizeof cb);
    cb.response = dl_cb_response;
    cb.data = dl_cb_data;
    cb.done = dl_cb_done;

    g_up.xfer = au_http_start(net, &rq, &cb);
    au_http_request_free(&rq);
    if (!g_up.xfer) {
        g_up.state = UP_IDLE;
        show_err_alert("Could not start download of the new Milla binary.");
    }
}

/* Preserve the user's custom Get Info -> Memory ('SIZE' -1) partition if larger. */
static void preserve_memory_size_resource(const FSSpec *new_spec)
{
    uint32_t cur_pref = 0, cur_min = 0;
    short saved = CurResFile();
    Handle cur_h = Get1Resource('SIZE', -1);
    if (cur_h && GetHandleSize(cur_h) >= 10) {
        const uint8_t *p = (const uint8_t *)*cur_h;
        cur_pref = rd32_be(p + 2);
        cur_min = rd32_be(p + 6);
    }
    if (cur_pref == 0 && cur_min == 0)
        return;

    short rref = FSpOpenResFile(new_spec, fsRdWrPerm);
    if (rref != -1) {
        UseResFile(rref);
        Handle nh = Get1Resource('SIZE', -1);
        if (nh && GetHandleSize(nh) >= 10) {
            uint8_t *np = (uint8_t *)*nh;
            uint32_t npref = rd32_be(np + 2);
            uint32_t nmin = rd32_be(np + 6);
            bool dirty = false;
            if (cur_pref > npref) {
                np[2] = (uint8_t)(cur_pref >> 24);
                np[3] = (uint8_t)(cur_pref >> 16);
                np[4] = (uint8_t)(cur_pref >> 8);
                np[5] = (uint8_t)cur_pref;
                dirty = true;
            }
            if (cur_min > nmin) {
                np[6] = (uint8_t)(cur_min >> 24);
                np[7] = (uint8_t)(cur_min >> 16);
                np[8] = (uint8_t)(cur_min >> 8);
                np[9] = (uint8_t)cur_min;
                dirty = true;
            }
            if (dirty) {
                ChangedResource(nh);
                WriteResource(nh);
                UpdateResFile(rref);
            }
        }
        CloseResFile(rref);
        UseResFile(saved);
    }
}

static void apply_staged_binary_and_restart(void)
{
    set_status_text("Installing new binary...");
    close_staging_files(false);

    /* Set Finder type/creator/flags (clear hasBeenInited so icon refreshes). */
    FInfo fi;
    if (FSpGetFInfo(&g_up.new_spec, &fi) == noErr) {
        fi.fdType = 'APPL';
        fi.fdCreator = 'AURA';
        fi.fdFlags = (SInt16)(g_up.mb_flags & ~0x0100u);
        FSpSetFInfo(&g_up.new_spec, &fi);
    }

    preserve_memory_size_resource(&g_up.new_spec);
    FlushVol(NULL, g_up.new_spec.vRefNum);

    /* Remove any stale Milla.old first. */
    FSSpec old_spec;
    if (FSMakeFSSpec(g_up.app_spec.vRefNum, g_up.app_spec.parID, (ConstStr255Param) "\pMilla.old", &old_spec) == noErr) {
        (void)FSpRstFLock(&old_spec);
        (void)FSpDelete(&old_spec);
    }

    /* Rename running binary -> Milla.old, then Milla.new -> original name. */
    OSErr err = FSpRename(&g_up.app_spec, (ConstStr255Param) "\pMilla.old");
    if (err != noErr) {
        FSpDelete(&g_up.new_spec);
        g_up.new_spec.name[0] = 0;
        g_up.state = UP_IDLE;
        char msg[128];
        snprintf(msg, sizeof msg, "Could not replace running Milla binary (error %d).", (int)err);
        set_status_text(msg);
        show_err_alert(msg);
        return;
    }

    err = FSpRename(&g_up.new_spec, g_up.app_spec.name);
    if (err != noErr) {
        /* Roll back so the original binary stays intact. */
        FSSpec renamed_old;
        if (FSMakeFSSpec(g_up.app_spec.vRefNum, g_up.app_spec.parID, (ConstStr255Param) "\pMilla.old", &renamed_old) ==
            noErr)
            FSpRename(&renamed_old, g_up.app_spec.name);
        FSpDelete(&g_up.new_spec);
        g_up.new_spec.name[0] = 0;
        g_up.state = UP_IDLE;
        char msg[128];
        snprintf(msg, sizeof msg, "Could not move new Milla into place (error %d).", (int)err);
        set_status_text(msg);
        show_err_alert(msg);
        return;
    }

    FlushVol(NULL, g_up.app_spec.vRefNum);
    g_up.new_spec.name[0] = 0;
    g_up.state = UP_IDLE;
    g_up.relaunch_spec = g_up.app_spec;
    g_up.relaunch_pending = true;
    g_quitting = true; /* main.c exits cleanly and calls mac_updater_finish_relaunch() */
}

/* ---- Public lifecycle ---- */

void mac_updater_startup(void)
{
    memset(&g_up, 0, sizeof g_up);
    au_buf_init(&g_up.manifest_buf);
    snprintf(g_up.status, sizeof g_up.status, "Current version: %s", AU_VERSION);
    g_up.status_gen = 1;

    /* Clean up Milla.old (and any interrupted Milla.new) left by a previous update. */
    FSSpec app;
    if (get_running_app_spec(&app)) {
        FSSpec old_spec;
        if (FSMakeFSSpec(app.vRefNum, app.parID, (ConstStr255Param) "\pMilla.old", &old_spec) == noErr) {
            (void)FSpRstFLock(&old_spec);
            if (FSpDelete(&old_spec) == noErr) {
                FlushVol(NULL, app.vRefNum);
            } else {
                /* Old process may still be finishing its exit; retry several times. */
                g_up.cleanup_old_pending = true;
                g_up.cleanup_old_tries = 10;
                g_up.cleanup_after_tick = TickCount() + 90u;
            }
        }
        FSSpec tmp_new;
        if (FSMakeFSSpec(app.vRefNum, app.parID, (ConstStr255Param) "\pMilla.new", &tmp_new) == noErr) {
            (void)FSpRstFLock(&tmp_new);
            if (FSpDelete(&tmp_new) == noErr)
                FlushVol(NULL, app.vRefNum);
        }
    }

    /* Always fetch the PQ-signed build list on startup to enforce revocations/blacklist;
     * check_updates controls whether non-critical update prompts appear. */
    start_manifest_check(g_browser && g_browser->prefs.check_updates, true);
}

bool mac_updater_busy(void)
{
    return g_up.state != UP_IDLE;
}

void mac_updater_idle(void)
{
    if (g_up.cleanup_old_pending && TickCount() >= g_up.cleanup_after_tick) {
        FSSpec app, old_spec;
        bool gone = true;
        if (get_running_app_spec(&app) &&
            FSMakeFSSpec(app.vRefNum, app.parID, (ConstStr255Param) "\pMilla.old", &old_spec) == noErr) {
            (void)FSpRstFLock(&old_spec);
            if (FSpDelete(&old_spec) == noErr) {
                FlushVol(NULL, app.vRefNum);
            } else {
                gone = false;
            }
        }
        if (gone || --g_up.cleanup_old_tries <= 0)
            g_up.cleanup_old_pending = false;
        else
            g_up.cleanup_after_tick = TickCount() + 120u;
    }

    if (g_up.pending_blacklist) {
        g_up.pending_blacklist = false;
        char hdr[192];
        snprintf(hdr, sizeof hdr,
                 "Milla %s has been blacklisted by the maintainer and cannot run.", AU_VERSION);
        Str255 pHdr, pReason;
        mac_pstr(hdr, pHdr);
        mac_pstr(g_up.blacklist_reason[0] ? g_up.blacklist_reason : "This build was revoked.", pReason);
        ParamText(pHdr, pReason, (ConstStringPtr) "\p", (ConstStringPtr) "\p");
        InitCursor();
        int safe_idx = -1;
        for (int i = 0; i < g_up.nbuilds; i++) {
            if (strcmp(g_up.builds[i].version, AU_VERSION) != 0) {
                safe_idx = i;
                break;
            }
        }
        if (StopAlert(139, NULL) == 1 && safe_idx >= 0) {
            start_install_build(safe_idx);
        } else {
            g_quitting = true;
        }
        return;
    }

    if (g_up.state == UP_DOWNLOADING)
        update_progress_win();

    if (g_up.pending_fail) {
        char msg[160];
        snprintf(msg, sizeof msg, "%s", g_up.err_msg[0] ? g_up.err_msg : "Update failed.");
        bool was_dl = (g_up.state == UP_DOWNLOADING);
        cancel_active_transfer();
        close_progress_win();
        set_status_text(msg);
        if (was_dl || !g_up.startup_silent)
            show_err_alert(msg);
        if (g_up.blacklisted)
            g_quitting = true;
        return;
    }

    if (g_up.pending_prompt) {
        g_up.pending_prompt = false;
        g_up.startup_prompt = false;
        if (g_up.nbuilds > 0 && compare_ver(g_up.builds[0].version, AU_VERSION) > 0) {
            char line[220];
            unsigned long kb = g_up.builds[0].size ? (unsigned long)(g_up.builds[0].size / 1024u) : 4400ul;
            snprintf(line, sizeof line,
                     "Milla %s is available (you have %s). Download the app binary (%lu KB) and restart Milla?",
                     g_up.builds[0].version, AU_VERSION, kb);
            Str255 p, pNotes;
            mac_pstr(line, p);
            mac_pstr(g_up.builds[0].notes[0] ? g_up.builds[0].notes : "No release notes available.", pNotes);
            ParamText(p, pNotes, (ConstStringPtr) "\p", (ConstStringPtr) "\p");
            InitCursor();
            if (CautionAlert(138, NULL) == 1)
                start_install_build(0);
        }
        return;
    }

    if (g_up.pending_apply) {
        g_up.pending_apply = false;
        close_progress_win();
        apply_staged_binary_and_restart();
        return;
    }
}

static OSErr relaunch_via_finder(const FSSpec *app_spec)
{
    OSType finder = 'MACS';
    AEAddressDesc target = {typeNull, NULL};
    AppleEvent ae = {typeNull, NULL};
    AppleEvent reply = {typeNull, NULL};
    AEDescList list = {typeNull, NULL};
    OSErr err = AECreateDesc(typeApplSignature, &finder, sizeof finder, &target);
    if (err != noErr)
        return err;
    err = AECreateAppleEvent(kCoreEventClass, kAEOpenDocuments, &target, kAutoGenerateReturnID, kAnyTransactionID, &ae);
    if (err == noErr)
        err = AECreateList(NULL, 0, false, &list);
    if (err == noErr)
        err = AEPutPtr(&list, 0, typeFSS, app_spec, sizeof *app_spec);
    if (err == noErr)
        err = AEPutParamDesc(&ae, keyDirectObject, &list);
    if (err == noErr)
        err = AESend(&ae, &reply, kAENoReply, kAENormalPriority, kAEDefaultTimeout, NULL, NULL);
    AEDisposeDesc(&list);
    AEDisposeDesc(&reply);
    AEDisposeDesc(&ae);
    AEDisposeDesc(&target);
    return err;
}

void mac_updater_finish_relaunch(void)
{
    if (!g_up.relaunch_pending)
        return;
    g_up.relaunch_pending = false;
    FlushVol(NULL, g_up.relaunch_spec.vRefNum);
    FSSpec fresh;
    if (FSMakeFSSpec(g_up.relaunch_spec.vRefNum, g_up.relaunch_spec.parID, g_up.relaunch_spec.name, &fresh) != noErr)
        fresh = g_up.relaunch_spec;
    /* Queue 'odoc' to Finder with kAENoReply (does not yield), then ExitToShell()
     * immediately so Process Manager frees our 64 MB partition before Finder
     * launches the new Milla; LaunchApplication without launchContinue fails
     * with memFullErr (-108) on 164 MB machines because it allocates the new
     * partition before freeing the caller's. */
    if (relaunch_via_finder(&fresh) == noErr)
        ExitToShell();
    LaunchParamBlockRec lp;
    memset(&lp, 0, sizeof lp);
    lp.launchBlockID = extendedBlock;
    lp.launchEPBLength = extendedBlockLen;
    lp.launchControlFlags = (LaunchFlags)(launchContinue | 0x0800 | 0x0400); /* launchNoFileFlags | launchUseMinimum */
    lp.launchAppSpec = &fresh;
    (void)LaunchApplication(&lp);
}

/* ---- Preferences -> General embedded controls ---- */

static ControlHandle make_ctl(WindowPtr win, ControlHandle pane, short proc, short x, short y, short w, short h,
                              const char *title, short val, short min, short max)
{
    Rect r;
    SetRect(&r, x, y, (short)(x + w), (short)(y + h));
    Str255 t;
    mac_pstr(title ? title : "", t);
    ControlHandle c = NewControl(win, &r, t, true, val, min, max, proc, 0);
    if (!c)
        mac_out_of_memory(256);
    EmbedControl(c, pane);
    return c;
}

static void set_ctl_static(ControlHandle c, const char *utf8)
{
    if (!c)
        return;
    size_t n;
    char *r = mac_utf8_to_roman(utf8 ? utf8 : "", &n);
    SetControlData(c, 0, kAuControlStaticTextTextTag, (Size)n, r);
    au_free(r);
}

static void rebuild_builds_popup(void)
{
    if (!g_up.pop_builds)
        return;
    MenuHandle m = GetMenuHandle(UPDATER_POPUP_MENU);
    if (!m)
        return;
    short cnt = CountMItems(m);
    for (short i = cnt; i >= 1; i--)
        DeleteMenuItem(m, i);

    int sel = 1;
    if (g_up.nbuilds == 0) {
        mac_append_item(m, g_up.state == UP_CHECKING ? "Checking..." : "(click Check Now)");
    } else {
        for (int i = 0; i < g_up.nbuilds; i++) {
            char label[96];
            int cmp = compare_ver(g_up.builds[i].version, AU_VERSION);
            if (cmp == 0) {
                snprintf(label, sizeof label, "%s (current)", g_up.builds[i].version);
                sel = i + 1;
            } else if (cmp > 0) {
                snprintf(label, sizeof label, "%s (update)", g_up.builds[i].version);
                if (i == 0)
                    sel = 1;
            } else {
                snprintf(label, sizeof label, "%s (%s)", g_up.builds[i].version,
                         g_up.builds[i].date[0] ? g_up.builds[i].date : "older");
            }
            mac_append_item(m, label);
        }
    }
    SetControlMaximum(g_up.pop_builds, CountMItems(m));
    SetControlValue(g_up.pop_builds, (short)sel);
    g_up.shown_nbuilds = g_up.nbuilds;
}

static void refresh_prefs_controls(bool redraw)
{
    if (!g_up.prefs_win)
        return;
    bool busy = (g_up.state != UP_IDLE);
    if (g_up.shown_nbuilds != g_up.nbuilds) {
        rebuild_builds_popup();
        if (redraw && g_up.pop_builds)
            Draw1Control(g_up.pop_builds);
    }
    if (g_up.shown_gen != g_up.status_gen) {
        g_up.shown_gen = g_up.status_gen;
        set_ctl_static(g_up.lbl_status, g_up.status);
        if (redraw && g_up.lbl_status)
            Draw1Control(g_up.lbl_status);
    }
    if (g_up.shown_busy != busy || redraw) {
        g_up.shown_busy = busy;
        if (g_up.btn_check) {
            Str255 t;
            mac_pstr(g_up.state == UP_DOWNLOADING ? "Cancel" : "Check Now", t);
            SetControlTitle(g_up.btn_check, t);
            HiliteControl(g_up.btn_check, (g_up.state == UP_CHECKING) ? 255 : 0);
            if (redraw)
                Draw1Control(g_up.btn_check);
        }
        if (g_up.btn_install) {
            bool can_inst = (!busy && g_up.nbuilds > 0);
            HiliteControl(g_up.btn_install, can_inst ? 0 : 255);
            if (redraw)
                Draw1Control(g_up.btn_install);
        }
    }
}

void prefs_updater_build(WindowPtr win, ControlHandle pane, short y_row)
{
    g_up.prefs_win = win;
    g_up.prefs_pane = pane;

    /* Row 1: [Check Now] + status text */
    g_up.btn_check = make_ctl(win, pane, kAuControlPushButtonProc, 170, y_row, 108, 20, "Check Now", 0, 0, 0);
    g_up.lbl_status = make_ctl(win, pane, kAuControlStaticTextProc, 286, (short)(y_row + 3), 295, 16, NULL, 0, 0, 0);
    AuControlFontStyleRec st;
    memset(&st, 0, sizeof st);
    st.flags = kAuControlUseFontMask;
    st.font = kAuControlFontSmallSystemFont;
    SetControlFontStyle(g_up.lbl_status, &st);

    /* Row 2: Switch build: [popup] [Install] */
    short y2 = (short)(y_row + 28);
    g_up.lbl_switch = make_ctl(win, pane, kAuControlStaticTextProc, 30, (short)(y2 + 2), 130, 16, NULL, 0, 0, 0);
    set_ctl_static(g_up.lbl_switch, "Switch build:");

    MenuHandle m = GetMenuHandle(UPDATER_POPUP_MENU);
    if (m) {
        DeleteMenu(UPDATER_POPUP_MENU);
        DisposeMenu(m);
    }
    m = NewMenu(UPDATER_POPUP_MENU, (ConstStr255Param) "\p");
    if (!m)
        mac_out_of_memory(256);
    mac_append_item(m, "(loading...)");
    InsertMenu(m, -1);
    g_up.pop_builds =
        make_ctl(win, pane, kAuControlPopupButtonProc, 170, y2, 210, 20, NULL, 0, UPDATER_POPUP_MENU, 0);
    g_up.btn_install = make_ctl(win, pane, kAuControlPushButtonProc, 390, y2, 100, 20, "Install...", 0, 0, 0);

    g_up.shown_gen = 0;
    g_up.shown_nbuilds = -1;
    g_up.shown_busy = false;
    rebuild_builds_popup();
    refresh_prefs_controls(false);

    /* Automatically fetch build list once when opening Preferences if not loaded yet. */
    if (!g_up.loaded_once && g_up.state == UP_IDLE)
        start_manifest_check(false, false);
}

bool prefs_updater_click(ControlHandle c)
{
    if (!c)
        return false;
    if (c == g_up.btn_check) {
        if (g_up.state == UP_DOWNLOADING) {
            cancel_active_transfer();
            close_progress_win();
            set_status_text("Download cancelled.");
        } else {
            start_manifest_check(false, false);
        }
        refresh_prefs_controls(true);
        return true;
    }
    if (c == g_up.pop_builds)
        return true;
    if (c == g_up.btn_install) {
        if (g_up.state != UP_IDLE || g_up.nbuilds == 0 || !g_up.pop_builds)
            return true;
        int idx = GetControlValue(g_up.pop_builds) - 1;
        if (idx < 0 || idx >= g_up.nbuilds)
            return true;
        const UpBuild *b = &g_up.builds[idx];
        int cmp = compare_ver(b->version, AU_VERSION);
        const char *verb = (cmp > 0) ? "Update to" : ((cmp < 0) ? "Downgrade to" : "Reinstall");
        char line[220];
        unsigned long kb = b->size ? (unsigned long)(b->size / 1024u) : 4400ul;
        snprintf(line, sizeof line, "%s Milla %s (%lu KB app binary) and restart Milla now?", verb, b->version, kb);
        Str255 p, pNotes;
        mac_pstr(line, p);
        mac_pstr(b->notes[0] ? b->notes : "No release notes available.", pNotes);
        ParamText(p, pNotes, (ConstStringPtr) "\p", (ConstStringPtr) "\p");
        InitCursor();
        if (CautionAlert(138, NULL) == 1) {
            start_install_build(idx);
            refresh_prefs_controls(true);
        }
        return true;
    }
    return false;
}

void prefs_updater_idle(WindowPtr win)
{
    if (!g_up.prefs_win || g_up.prefs_win != win)
        return;
    bool busy = (g_up.state != UP_IDLE);
    if (g_up.shown_gen != g_up.status_gen || g_up.shown_nbuilds != g_up.nbuilds || g_up.shown_busy != busy) {
        GrafPtr saved;
        GetPort(&saved);
        SetPort((GrafPtr)win);
        refresh_prefs_controls(true);
        SetPort(saved);
    }
}

void prefs_updater_close(void)
{
    MenuHandle m = GetMenuHandle(UPDATER_POPUP_MENU);
    if (m) {
        DeleteMenu(UPDATER_POPUP_MENU);
        DisposeMenu(m);
    }
    g_up.prefs_win = NULL;
    g_up.prefs_pane = NULL;
    g_up.btn_check = NULL;
    g_up.lbl_status = NULL;
    g_up.lbl_switch = NULL;
    g_up.pop_builds = NULL;
    g_up.btn_install = NULL;
}
