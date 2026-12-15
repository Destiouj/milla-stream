/* Browser preferences: a typed struct, its defaults, and the key=value
 * text file it is stored in. Portable C99; the platform reads and writes
 * the file and passes the bytes here.
 *
 * To read a setting, read the field of AuPrefs. Settings whose subsystems
 * do not exist yet (JavaScript, images, cookies, privacy, proxies, caches,
 * downloads) are here already, so the preferences window can show and
 * edit them and the subsystems read them from this struct when they
 * arrive.
 *
 * File format: UTF-8 text, one "key=value" per line. Lines starting with
 * '#' and blank lines are ignored. In values, "\n" is a newline and "\\"
 * a backslash. Booleans are "true"/"false", numbers decimal, enums by
 * name (see the table in prefs.c). Keys Aura does not know are kept, in
 * order, and written back unchanged, so a newer version's settings
 * survive an older one. A missing key keeps its default; an out-of-range
 * value is clamped. */
#ifndef AURA_BROWSER_PREFS_H
#define AURA_BROWSER_PREFS_H

#include "../core/core.h"

typedef enum { AU_TABS_TOP, AU_TABS_LEFT } AuTabPosition;
typedef enum { AU_STARTUP_HOME, AU_STARTUP_BLANK, AU_STARTUP_RESTORE } AuStartup;
typedef enum { AU_COOKIES_ALL, AU_COOKIES_SAME_SITE, AU_COOKIES_NONE } AuCookiePolicy;
typedef enum { AU_BLOCK_UPDATE_DAILY, AU_BLOCK_UPDATE_WEEKLY, AU_BLOCK_UPDATE_NEVER } AuBlockUpdate;
/* Appearance: follow the system's light or dark setting, or force one. */
typedef enum { AU_SCHEME_SYSTEM, AU_SCHEME_LIGHT, AU_SCHEME_DARK } AuColorScheme;
/* The colours decoded images are kept in (content.image_colors):
 * Automatic follows the screen (AuBrowserHost.screen_bits), so nothing
 * is lost that the screen would show; the others keep opaque still
 * images in 32, 16 or 8 bits, dithered (au_image_cache_set_depth). */
typedef enum { AU_IMGCOL_AUTO, AU_IMGCOL_MILLIONS, AU_IMGCOL_THOUSANDS, AU_IMGCOL_256 } AuImageColors;
/* What the user agent says Aura is, built from three choices (see
 * au_prefs_user_agent): the browser (network.identify; Custom sends the
 * string in network.user_agent), the operating system (network.os) and
 * the processor (network.cpu). "This computer" is the real one. */
typedef enum {
    AU_IDENTIFY_AURA,
    AU_IDENTIFY_CHROME,
    AU_IDENTIFY_SAFARI,
    AU_IDENTIFY_FIREFOX,
    AU_IDENTIFY_CUSTOM
} AuIdentify;
typedef enum { AU_UAOS_THIS, AU_UAOS_MACOS9, AU_UAOS_MACOSX, AU_UAOS_MACOS, AU_UAOS_WINDOWS, AU_UAOS_LINUX } AuUaOs;
typedef enum { AU_UACPU_THIS, AU_UACPU_PPC, AU_UACPU_X86_64, AU_UACPU_ARM } AuUaCpu;

/* Limits the window and the file parser apply. */
#define AU_TAB_COLUMN_MIN 100
#define AU_TAB_COLUMN_MAX 400

typedef struct AuPrefsExtra {
    char *key, *value;
} AuPrefsExtra;

typedef struct AuPrefs {
    /* General */
    char *home_page;
    AuStartup startup;
    AuTabPosition tab_position;
    int tab_column_width; /* pixels, for AU_TABS_LEFT */
    bool show_memory;     /* View > Show Memory Use: the readout at the status bar's right end */
    char *search_template; /* "%s" is replaced by the query */
    /* Light or dark, for pages (prefers-color-scheme) and, where the port
     * draws native chrome, the chrome; System follows the platform
     * (au_browser_set_system_dark). */
    AuColorScheme color_scheme;
    /* Performance */
    /* Light mode: enables faster engine shortcuts, defers lazy images,
     * and skips web fonts, shadows, animations and extra CSS. Off by
     * default so standard mode matches the 0.11.50 engine. */
    bool light_mode;
    /* Fast flat rendering: ignores visual polish (no rounded corners,
     * shadows, gradients, background images, masks, clip-paths, opacity
     * layers, or bilinear image smoothing) while keeping page layout. */
    bool flat_render;
    /* Minimal CSS: skips downloading and applying page stylesheets
     * (<link> and <style>) for maximum speed on heavy sites. */
    bool no_author_css;
    /* Skip heavy SSR JS: skips React/SPA hydration modules on pages already
     * rendered by the server (e.g. GitHub repos/files/releases) and blocks
     * analytics/telemetry scripts. */
    bool skip_ssr_js;

    /* Fonts: family names and sizes in pixels */
    char *font_serif, *font_sans, *font_mono;
    int font_size, font_size_mono, font_size_min;

    /* Content */
    bool javascript;
    /* Script memory limits in KB (scriptmem.h): 0 is Automatic, which
     * follows the memory the machine has free; -1 (AU_MEM_UNLIMITED) is
     * Unlimited; a number is the user's own limit, 4 MB to 256 MB. They
     * apply to pages loaded afterwards. */
    int script_memory_kb, worker_memory_kb;
    /* Decoded images per page, in KB (scriptmem.h): 0 is Automatic, -1
     * Unlimited. */
    int image_memory_kb;
    AuImageColors image_colors;
    bool load_images;
    bool block_popups;

    /* Privacy and security */
    AuCookiePolicy cookies;
    bool block_third_party_cookies;
    bool send_dnt;      /* DNT: 1 */
    bool send_gpc;      /* Sec-GPC: 1 */
    bool https_first;   /* try HTTPS, warn before falling back to HTTP */
    bool legacy_tls;    /* allow old servers without forward secrecy (TLS 1.2 RSA key exchange) */
    bool block_trackers; /* host list of trackers and advertisers */
    bool warn_app_downloads;
    bool clear_history_on_quit, clear_cookies_on_quit, clear_cache_on_quit;
    bool history_enabled;
    int history_days;

    /* Network */
    char *http_proxy_host;
    int http_proxy_port;
    char *https_proxy_host;
    int https_proxy_port;
    AuIdentify identify;
    AuUaOs ua_os;
    AuUaCpu ua_cpu;
    char *user_agent; /* the custom string, used when identify is AU_IDENTIFY_CUSTOM */
    int memory_cache_kb, disk_cache_kb;
    /* The document cache for Back and Forward: documents kept per tab
     * (0 turns it off) and the memory all kept documents may take. */
    int document_cache_pages, document_cache_kb;
    /* Unloading background tabs (browser.h, "Unloaded tabs"): the switch;
     * the free memory in KB under which the least recently used
     * background tab is unloaded; and the softer rule, a tab not looked
     * at for unload_idle_minutes (0: never) goes while less than
     * unload_idle_kb is free. unload_restored: a restored session loads
     * only each window's active tab, the others when first selected. */
    bool unload_tabs;
    int unload_free_kb, unload_idle_kb, unload_idle_minutes;
    bool unload_restored;

    /* Downloads */
    char *download_folder; /* platform path; "" for the default */
    bool decode_downloads; /* decode MacBinary and BinHex after download */

    /* Window size remembered between runs (content area, pixels; 0 for
     * the default). */
    int window_width, window_height;

    /* Where the developer windows were left: "name=x,y,w,h" items
     * separated by spaces (name: source, console, network, performance,
     * status, report), written by the shell. */
    char *dev_windows;

    /* Text zoom remembered per site: "key=percent" items separated by
     * spaces (au_browser_site_zoom). */
    char *zoom_sites;
    /* Cookie rules per site: "site=allow|session|block" items separated
     * by spaces, keyed by registrable domain (au_cookie_rules_parse). */
    char *cookie_sites;
    /* URLs other applications open (the GURL Apple event) go to a new
     * window rather than a new tab in the front window. */
    bool external_new_window;
    /* Check https://os94ever.arph.org/signed-updates.txt on startup for newer builds. */
    bool check_updates;
    /* Highest verified PQ-signed build list sequence number (anti-rollback). */
    int updates_min_seq;
    /* Optional GitHub fine-grained token for direct Report a Problem uploads
     * to Destiouj/milla-v (never included in bug reports). */
    char *github_token;

    /* Content blocking (block_trackers is the switch; src/net/blocklist.h).
     * block_lists: ids of the catalogue lists in use, separated by spaces.
     * block_custom: https URLs of lists the user added. block_allow and
     * block_deny: the user's own domains, never and always blocked.
     * block_sites_off: registrable domains of sites where nothing is
     * blocked. */
    char *block_lists, *block_custom, *block_allow, *block_deny, *block_sites_off;
    AuBlockUpdate block_update; /* how often the lists' publishers are asked */

    /* Keys this version does not know, kept for writing back. */
    AuPrefsExtra *extra;
    size_t nextra;
} AuPrefs;

void au_prefs_init(AuPrefs *p); /* defaults */
void au_prefs_free(AuPrefs *p);
void au_prefs_copy(AuPrefs *dst, const AuPrefs *src); /* dst must be free or uninitialised */

/* Sets a string field (frees the old value). */
void au_prefs_set_str(char **field, const char *value);

/* Parses a preferences file into p, which holds defaults or earlier
 * values. Returns false when the file looks damaged (binary bytes, or
 * lines that are not key=value): what could be read is still applied,
 * and the caller keeps the damaged file aside rather than overwriting it
 * silently. */
bool au_prefs_parse(AuPrefs *p, const char *data, size_t len);
/* The user agent to send and to show script: the browser network.identify
 * names (Aura, Chrome, Safari or Firefox, credits.h) on the operating
 * system and processor network.os and network.cpu name, or the custom
 * string (Aura's own when it is empty). The string is in a buffer the
 * next call overwrites. */
const char *au_prefs_user_agent(const AuPrefs *p);
/* Aura's own user agent on this computer (the default). */
const char *au_aura_user_agent(void);
void au_prefs_serialize(const AuPrefs *p, AuBuf *out);

/* Reads or writes one setting by its file key, as text. Returns false
 * for an unknown key (au_prefs_set then keeps it as an extra) or, for
 * au_prefs_get, writes "" to out. */
bool au_prefs_set(AuPrefs *p, const char *key, const char *value);
bool au_prefs_get(const AuPrefs *p, const char *key, AuBuf *out);

#endif
