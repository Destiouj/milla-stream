/* The browser model and controller: windows, tabs, each tab's
 * back/forward list, and the glue between the chrome (chrome.h), the
 * pages (page.h) and the global state (preferences, history,
 * bookmarks). Portable C99: the platform shell creates windows, feeds
 * events in, and paints and shows what this asks for through
 * AuBrowserHost. The host tool and the tests drive it the same way.
 *
 * To use it: create an AuBrowser with au_browser_new, load the saved
 * files into its prefs, history and bookmarks, create windows with
 * au_browser_window_new and give each a tab with au_bw_new_tab. Then
 * pass input to au_bw_mouse and au_bw_key, call au_bw_idle from the event
 * loop, and paint damaged areas with au_bw_paint when host->invalidate
 * reports them.
 *
 * Saving: prefs_gen, history.generation, bookmarks.generation and
 * session_gen change whenever the matching data does; the shell saves a
 * file a short while after its counter moves. */
#ifndef AURA_BROWSER_BROWSER_H
#define AURA_BROWSER_BROWSER_H

#include "bookmarks.h"
#include "../core/coro.h"
#include "chrome.h"
#include "downloads.h"
#include "history.h"
#include "page.h"
#include "prefs.h"

/* ---- Back/forward list ---- */

typedef struct AuNavEntry {
    char *url, *title;
    int scroll_y; /* where the page was scrolled when left */
    uint32_t id;  /* names the entry to the tab's page (the document cache); unique in its list */
} AuNavEntry;

typedef struct AuNavList {
    AuNavEntry *e;
    int n, cap;
    int index; /* the current entry; -1 when empty */
    uint32_t next_id;
} AuNavList;

#define AU_NAV_MAX 50 /* entries kept per tab; the oldest go first */

void au_nav_init(AuNavList *l);
void au_nav_free(AuNavList *l);
/* Adds url after the current entry, dropping the forward entries, and
 * makes it current. */
void au_nav_push(AuNavList *l, const char *url, const char *title);
AuNavEntry *au_nav_current(AuNavList *l);
bool au_nav_can_go(const AuNavList *l, int delta);
/* Moves by delta entries (negative is back). Returns the new current
 * entry, or NULL (and does not move) when out of range. */
AuNavEntry *au_nav_go(AuNavList *l, int delta);

/* ---- Browser ---- */

typedef struct AuBrowser AuBrowser;
typedef struct AuBrowserWindow AuBrowserWindow;
typedef struct AuTab AuTab;

/* What au_bw_* changed, for AuBrowserHost.changed. The model sends them
 * in both chrome modes; a port with native chrome refreshes only the
 * widgets a bit names. Several bits can arrive in one call. */
enum {
    AU_CHANGED_FIELD = 1,  /* the address field's text (au_bw_field_text) */
    AU_CHANGED_TITLE = 2,  /* the window title (au_bw_window_title) */
    AU_CHANGED_LAYOUT = 4, /* chrome rectangles moved: place native controls again */
    AU_CHANGED_SCROLL = 8, /* scroll position or range of the active tab (au_bw_scroll_pos, au_bw_scroll_max) */
    AU_CHANGED_MENUS = 16, /* tab list, history or bookmarks: rebuild menus */
    AU_CHANGED_FOCUS_FIELD = 32, /* put the keyboard focus in the address field */
    AU_CHANGED_FOCUS_PAGE = 64,  /* take it out of the field: keys go to the page */
    AU_CHANGED_TABS = 128,       /* a tab was added, closed or moved (au_bw_tab_count, au_bw_tab_info) */
    AU_CHANGED_TAB_INFO = 256,   /* a tab's title, address, icon, loading or unloaded state (au_bw_tab_info) */
    AU_CHANGED_ACTIVE_TAB = 512, /* another tab became active (au_bw_active_index) */
    AU_CHANGED_NAV = 1024,       /* Back, Forward or Reload/Stop of the active tab (au_bw_can_go, au_bw_loading) */
    AU_CHANGED_STATUS = 2048,    /* the status bar's text (au_bw_status_text) */
    AU_CHANGED_SECURITY = 4096,  /* the active tab's security state (au_bw_security) */
    AU_CHANGED_PROGRESS = 8192,  /* a tab's load progress, or the active tab's progress text or blocked count */
    AU_CHANGED_BOOKMARK = 16384, /* whether the active page is bookmarked (au_bw_is_bookmarked) */
    AU_CHANGED_MEMORY = 32768    /* the memory readout (au_bw_memory_text), or whether it is shown */
};

typedef struct AuBrowserHost {
    void *ctx;
    uint32_t (*time_ms)(void *ctx);
    AuTime (*now)(void *ctx);
    bool (*read_file_url)(void *ctx, const char *url, char **data, size_t *len);
    /* A rectangle of the window surface needs painting (au_bw_paint) and
     * showing. */
    void (*invalidate)(void *ctx, AuBrowserWindow *w, AuIRect r);
    void (*changed)(void *ctx, AuBrowserWindow *w, unsigned what);
    /* The window's last tab closed: the shell closes the window and calls
     * au_browser_window_free. */
    void (*close_window)(void *ctx, AuBrowserWindow *w);
    /* Optional. An address Aura does not open itself (mailto:, ftp:,
     * news:...; see au_browser_opens_url) was navigated to: the shell
     * hands it to a helper application and returns true, or returns
     * false and the tab shows that Aura cannot open it. */
    bool (*open_external)(void *ctx, const char *url);
    /* Optional. Asked before a download is added (Save Link As, or a page
     * that is a file): the shell may warn (for example before an
     * application) and return false to drop it. name is the sanitized
     * file name. */
    bool (*confirm_download)(void *ctx, const char *url, const char *name, const char *mime);
    /* Optional. A download was added (the shell shows the Downloads
     * window). */
    void (*download_added)(void *ctx, AuDownload *d);
    /* Optional, for forms. A select's pop-up menu of n items over window
     * rectangle at, item selected checked: returns the item chosen or -1.
     * Without it a click steps through the options. */
    int (*popup)(void *ctx, AuBrowserWindow *w, const AuPopupItem *items, int n, int selected, AuIRect at);
    /* Asks for files for an input type=file: true with *files (n of them,
     * au_alloc'd with their names, types and bytes, taken over). */
    bool (*choose_file)(void *ctx, bool multiple, AuControlFile **files, uint32_t *n);
    /* A yes or no question (resending a form, sending one from a secure
     * page over plain http). Without it the answer is yes. */
    bool (*confirm)(void *ctx, AuBrowserWindow *w, const char *message);
    /* Optional. The page scrolled and the pixels already painted in area
     * (the page rectangle) stay right moved by (dx, dy): the shell moves
     * them (in its surface and on screen) before painting what is
     * invalidated next. The model invalidates the exposed strips itself
     * after this call. Without it, a scroll invalidates the whole page.
     * AuPresent (present.h) does the bookkeeping. */
    void (*scroll_area)(void *ctx, AuBrowserWindow *w, AuIRect area, int dx, int dy);
    /* Optional. Fills buf with len bytes from the platform's
     * cryptographic random source (the one the network stack uses,
     * AuNetOps.entropy) and returns true, or returns false when the
     * source has not gathered enough entropy yet. Pages get
     * crypto.getRandomValues and crypto.randomUUID from it; a false
     * return makes the call throw. Never return weaker bytes. Without it
     * pages have no crypto object. */
    bool (*random)(void *ctx, void *buf, size_t len);
    /* Optional. Coroutines (core/coro.h), which let a page's workers run
     * on their own stacks and yield to the event loop. Without them a
     * worker runs one task at a time on the caller's stack. The struct
     * must outlive the browser. */
    const AuCoroOps *coro;
    /* Optional. Coroutines a page's own script may run on, so that a
     * long task parks every 100 ms and the window scrolls and paints
     * meanwhile (page.h, AuPageEnv.script_coro). Give them only where a
     * coroutine runs on the thread of the user interface, as the Thread
     * Manager's cooperative threads do: the page's script calls the
     * shell's callbacks (titles, invalidation, dialogs) from its stack.
     * The GTK and Cocoa shells give ucontext stacks on the main thread
     * (au_posix_ucoro_ops); the host tool gives the POSIX thread ones. */
    const AuCoroOps *script_coro;
    /* Optional. The bits per pixel of the main screen (Mac OS 9: the main
     * device's depth). With "Image colours: Same as the screen" a screen
     * of thousands of colours keeps images in 16 bits and one of 256 in
     * 8 (prefs.h, AuImageColors); without it images stay in 32. */
    int (*screen_bits)(void *ctx);
    /* Optional. The memory the application can still get, in KB (Mac
     * OS 9: free application heap plus free temporary memory). The
     * Automatic script memory limits follow it (scriptmem.h); without it
     * they take the values for an unknown machine. */
    uint32_t (*memory_free_kb)(void *ctx);
    /* Optional. Tells the user something with an OK button: message is
     * the alert's main line, detail (may be NULL) explains it. Called
     * from au_bw_idle, never with script on the stack (a page's script
     * that ran out of memory). Without it nothing is shown; the console
     * still has the line. */
    void (*notice)(void *ctx, AuBrowserWindow *w, const char *message, const char *detail);
    /* Optional. Puts UTF-8 text on the system clipboard: a page's
     * navigator.clipboard.writeText during a click or key press. Without
     * it writeText rejects. */
    void (*copy_text)(void *ctx, const char *utf8, size_t len);
    /* Optional. Embedded native video playback (QuickTime 6 on Mac OS 9):
     * streams url inside doc_rect (document coordinates relative to page
     * origin), or stops the active player in w. Keep new callbacks at the
     * end so positional initializers stay valid. */
    bool (*video_play)(void *ctx, AuBrowserWindow *w, const char *url, AuIRect doc_rect);
    void (*video_stop)(void *ctx, AuBrowserWindow *w);
} AuBrowserHost;

struct AuTab {
    uint32_t id;
    AuBrowserWindow *win;
    AuNavList nav;
    AuPage *page;
    char *status;
    int scroll_x, scroll_y;
    bool loading;
    bool close_pending; /* opened only for a download: closed at the next idle */
    /* The tab's sessionStorage: a namespace of the browser's storage
     * service. It belongs to the tab, not to a document, so it outlives
     * navigations, kept documents and an unloaded page. */
    uint32_t storage_ns;
    uint32_t shown_ms;  /* when the tab was last the active one (the host's clock) */
};

struct AuBrowserWindow {
    AuBrowser *browser;
    void *platform; /* the shell's window */
    AuTab **tabs;
    int ntabs, cap, active;
    int width, height;
    int x, y; /* the window's position on screen (set by the shell; -1 when not known), for the session */
    int tab_scroll;
    AuChromeLayout layout;
    AuHit hover, pressed;
    int drag_tab; /* tab being dragged, or -1 */
    int drag_x, drag_y;
    int mouse_x, mouse_y; /* the pointer's last position (window), for hover after scrolling */
    bool mouse_in_page;
    bool drag_moved;
    int split_x, split_w; /* splitter drag start */
    char *field;          /* address field text while edited, else NULL */
    bool field_focused;
    bool native_field;    /* the shell edits the field natively */
    bool native_standins; /* paint scroll bar and grow box stand-ins */
    /* Native chrome (au_browser_window_new_native): the surface holds only
     * the page and the port shows tabs, toolbar, status and scroll bars
     * with its own widgets. Fixed when the window is made. */
    bool native_chrome;
    bool active_window;
    int throbber_frame;
    uint32_t throbber_ms;
    uint32_t icon_serial; /* the icon store's state the tabs were last painted for */
    AuFontList *label_list, *small_list; /* the chrome's fonts, made on first paint */
    bool painting;      /* inside au_bw_paint */
    bool hscroll_dirty; /* the page width changed during a paint: check the scroll bar at the next idle */
    /* The page scrolled under a resting pointer: hover follows once the
     * scrolling has paused (AU_REHOVER_MS after scrolled_ms), not at every
     * step, since a hover change can restyle the whole document. */
    bool rehover_pending;
    uint32_t scrolled_ms;
    struct AuBench *bench; /* about:bench under way in this window (bench.h), or NULL */
    /* The memory readout (View > Show Memory Use) as last shown, and
     * when it was last measured. */
    char memory_text[128];
    uint32_t memory_ms;
};

#define AU_REHOVER_MS 150

#define AU_MAX_FETCHERS 8
#define AU_MAX_CLOSED_TABS 10

struct AuBrowser {
    AuPrefs prefs;
    AuHistory history;
    AuBookmarks bookmarks;
    AuDownloads downloads; /* the shell sets its transfer source (au_sim_source until it does) */
    AuFontSet *fonts;
    AuBrowserHost host;
    AuBrowserWindow **windows;
    int nwindows;
    uint32_t prefs_gen, session_gen;
    uint32_t scroll_gen; /* any tab's scroll position changed (saved with the session, less often) */
    uint32_t next_tab_id;
    uint32_t highlight;  /* selection colour (paint ARGB) for new tabs; 0 for the default */
    bool system_dark;    /* the platform is set to dark (au_browser_set_system_dark), for System */
    char *find_text;     /* the last Find, for Find Again; NULL before one */
    bool find_case;      /* it was case-sensitive */
    /* Optional, set by the shell: the blocking preferences changed in the
     * model (the per-site switch); pass them to the blocklists before the
     * page reloads. */
    void (*blocking_changed)(void *ctx);
    void *blocking_ctx;
    AuNavList closed[AU_MAX_CLOSED_TABS]; /* closed tabs' histories, oldest first */
    uint32_t closed_ns[AU_MAX_CLOSED_TABS]; /* and their sessionStorage namespaces */
    int nclosed;
    /* Web storage (net/web_storage.h): localStorage of every origin and
     * each tab's sessionStorage. The browser makes one in memory; a shell
     * that keeps files replaces it with au_browser_set_storage. */
    struct AuWebStorage *storage;
    bool own_storage;
    /* The functions of large scripts compiled at their first call
     * (js/js.h, AuJsHintStore; script_hints.h). NULL: none recorded.
     * A shell that keeps files sets it (au_app_net_start). */
    const struct AuJsHintStore *script_hints;
    /* The bytecode of large scripts, kept for later pages (js/js.h,
     * AuJsCodeStore; script_cache.h). NULL: none kept. */
    const struct AuJsCodeStore *script_code;
    struct {
        char scheme[16];
        AuPageFetcher fetcher;
    } fetchers[AU_MAX_FETCHERS]; /* see au_browser_set_fetcher */
    int nfetchers;
    struct AuFavicons *favicons; /* site icons by host (favicon.h) */
    /* Set by the shell to fetch site icons after each load (off by
     * default: an embedder or a test that scripts its server's responses
     * gets no requests it did not expect). The load_images preference
     * turns them off too. */
    bool site_icons;
    /* Unloaded tabs: the page au_bw_idle is calling now and how deep such
     * calls are nested (its document is in use and stays), when the
     * memory rule last ran, and how many tabs the rules have unloaded. */
    AuPage *idle_page;
    int idle_depth;
    uint32_t pressure_ms;
    uint32_t unloaded_count;
};

AuBrowser *au_browser_new(AuFontSet *fonts, const AuBrowserHost *host);
/* Frees the windows (without calling close_window) and everything else. */
void au_browser_free(AuBrowser *b);
/* Call after changing b->prefs: lays windows out again (tab position,
 * column width), repaints, and bumps prefs_gen. */
void au_browser_prefs_changed(AuBrowser *b);
/* The platform's light or dark setting changed (or was first read): it
 * decides the scheme while prefs.color_scheme is System. Mac OS 9 never
 * calls it, so System is light there. */
void au_browser_set_system_dark(AuBrowser *b, bool dark);
/* Whether pages get the dark colour scheme now: the Appearance
 * preference, or the platform's setting under System. */
bool au_browser_dark(const AuBrowser *b);
/* Call after changing b->bookmarks or b->history from outside (the
 * manager windows): updates the bookmark buttons and menus. */
void au_browser_bookmarks_changed(AuBrowser *b);
void au_browser_history_changed(AuBrowser *b);
/* Registers the fetcher pages use for URLs of scheme (lower case, no
 * ':'), replacing an earlier one; NULL removes it. A network stack calls
 * this for "http" and "https" at start-up, before windows open. */
void au_browser_set_fetcher(AuBrowser *b, const char *scheme, const AuPageFetcher *f);
/* Gives the browser the application's storage service in place of its
 * own (the shell attaches the cookie jar and the files to it, and frees
 * it after the browser). Call it before the first window opens: tabs
 * take their sessionStorage namespace from the service. */
void au_browser_set_storage(AuBrowser *b, struct AuWebStorage *ws);
/* Whether Aura opens url itself: about:, file:, view-source:, http:,
 * https:, a scheme with a fetcher, or text without a scheme. */
bool au_browser_opens_url(const AuBrowser *b, const char *url);
/* ---- The document cache (page.h) ----
 * Tabs keep the documents they leave for Back and Forward, up to
 * prefs.document_cache_pages each. au_browser_trim_documents drops the
 * oldest kept documents of all tabs until their estimated memory fits
 * prefs.document_cache_kb; au_bw_idle calls it. au_browser_release_documents
 * drops them all (low memory, Clear Private Data) and returns how many
 * went. au_browser_kept_documents counts them and adds up their
 * estimated bytes (bytes may be NULL). */
void au_browser_trim_documents(AuBrowser *b);
/* Drops the kept document hidden longest ago, in any tab (a shell short
 * of memory calls this); false when none is kept. */
bool au_browser_evict_document(AuBrowser *b);
size_t au_browser_release_documents(AuBrowser *b);
size_t au_browser_kept_documents(const AuBrowser *b, size_t *bytes);
/* ---- Unloaded tabs ----
 * A background tab can give up its document to save memory
 * (au_page_discard): the tab stays with its title (dimmed), icon,
 * address, back/forward list and scroll position, and loads again
 * through the history cache mode when it is selected.
 *
 * Which tabs: never a window's active tab, a tab that is loading, or one
 * whose page says something would be lost (au_page_can_discard: a POST
 * result, a changed form control, an unload listener, a worker, a
 * canvas with a bitmap, transfers under way).
 *
 * When: au_bw_idle applies the memory rules about once a second while
 * prefs.unload_tabs is on and the host reports free memory
 * (memory_free_kb). Under prefs.unload_free_kb free, a kept document
 * goes first (au_browser_evict_document), then the least recently shown
 * eligible tab, one per pass. Under prefs.unload_idle_kb free, a tab not
 * shown for prefs.unload_idle_minutes goes. au_browser_release_memory is
 * for the allocator's release handler: the kept documents, and when
 * there are none, every eligible tab.
 *
 * au_bw_unload_tab is the user's command (the tab's contextual menu) and
 * ignores the preference; au_bw_can_unload_tab says whether it would do
 * anything. au_browser_unload_lru unloads the least recently shown
 * eligible tab of any window; false when there is none. */
bool au_bw_can_unload_tab(AuBrowserWindow *w, int i);
bool au_bw_unload_tab(AuBrowserWindow *w, int i);
bool au_browser_unload_lru(AuBrowser *b);
/* The memory rules, with free_kb of memory free: returns true when a
 * kept document or a tab went. au_bw_idle calls it; tests call it with a
 * figure of their own. */
bool au_browser_memory_pressure(AuBrowser *b, uint32_t free_kb);
/* Frees what can be freed at once; returns how many documents went. */
size_t au_browser_release_memory(AuBrowser *b);
/* Whether any page is loading (the shell then idles more often). */
bool au_browser_busy(const AuBrowser *b);
/* Whether any page has work it could do now (au_page_ready): the shell
 * then polls for events without sleeping. */
bool au_browser_ready(const AuBrowser *b);

/* A window with no tabs yet; width and height are the content size. The
 * model lays out and paints the Platinum chrome (chrome.h) around the
 * page and routes clicks in it. */
AuBrowserWindow *au_browser_window_new(AuBrowser *b, int width, int height);
/* A window in native chrome mode: width and height are the page's size,
 * the surface au_bw_paint fills holds only the page, and mouse events
 * are in page coordinates. The port shows tabs, buttons, address field,
 * progress, status text and scroll bars with its own widgets, reads them
 * with the accessors below ("Native chrome") and calls the au_bw_*
 * actions; the AU_CHANGED_* bits say what to refresh. */
AuBrowserWindow *au_browser_window_new_native(AuBrowser *b, int width, int height);
void au_browser_window_free(AuBrowserWindow *w);

/* ---- Tabs ---- */
/* Opens url (NULL: about:blank) in a new tab at index (-1: after the
 * active tab), activating it when activate is set. Returns NULL when
 * the host's open_external took the address instead (the window keeps
 * its tabs; a window's first tab always opens). */
AuTab *au_bw_new_tab(AuBrowserWindow *w, const char *url, bool activate, int index);
/* The same for a tab that opener opened (a link in a new tab,
 * window.open, target=_blank): the new tab starts with a copy of the
 * opener's sessionStorage, as the standard says. */
AuTab *au_bw_open_from(AuBrowserWindow *w, AuTab *opener, const char *url, bool activate, int index);
/* Closes tab i. Closing the last tab asks the host to close the window. */
void au_bw_close_tab(AuBrowserWindow *w, int i);
void au_bw_select_tab(AuBrowserWindow *w, int i);
void au_bw_move_tab(AuBrowserWindow *w, int from, int to);
AuTab *au_bw_active_tab(AuBrowserWindow *w);
/* Opens a copy of tab i (its back/forward list, scroll position and
 * zoom) to its right and activates it. */
AuTab *au_bw_duplicate_tab(AuBrowserWindow *w, int i);
/* Command-click on Back or Forward: opens the entry delta steps away
 * in a new tab behind the active one, with a copy of its history. */
AuTab *au_bw_go_new_tab(AuBrowserWindow *w, int delta);
/* The back (dir < 0) or forward (dir > 0) entries of the active tab,
 * nearest first, for a history pop-up: up to cap items. The strings
 * belong to the tab and last until it navigates. */
typedef struct AuHistoryItem {
    int delta; /* for au_bw_go */
    const char *title, *url;
} AuHistoryItem;
int au_bw_history_items(AuBrowserWindow *w, int dir, AuHistoryItem *out, int cap);
/* Reopen Closed Tab: the most recently closed tab comes back (its
 * history and scroll position) after the active tab. The last
 * AU_MAX_CLOSED_TABS closed tabs are kept, across windows. */
bool au_browser_can_reopen(const AuBrowser *b);
AuTab *au_bw_reopen_closed_tab(AuBrowserWindow *w);
/* Closes every tab but tab keep, which becomes active. */
void au_bw_close_other_tabs(AuBrowserWindow *w, int keep);
void au_bw_reload_tab(AuBrowserWindow *w, int i);

/* ---- Navigation (active tab) ---- */
/* Address-field input: a URL, a path or a search (url.h). */
void au_bw_navigate_input(AuBrowserWindow *w, const char *text);
void au_bw_navigate(AuBrowserWindow *w, const char *url);
void au_bw_back(AuBrowserWindow *w);
void au_bw_forward(AuBrowserWindow *w);
void au_bw_go(AuBrowserWindow *w, int delta);
void au_bw_reload(AuBrowserWindow *w);
/* Shift- or Option-reload: fetches the page and its resources again,
 * bypassing the cache. */
void au_bw_reload_bypass(AuBrowserWindow *w);
void au_bw_stop(AuBrowserWindow *w);
/* Opens the certificate viewer (a new tab) for the active page; false
 * when the page has no certificate. Clicking the security indicator does
 * this. */
bool au_bw_show_certificate(AuBrowserWindow *w);
/* Downloads url into the download folder (Save Link As, Save Image As);
 * NULL when it is not http or https or the shell declined. */
AuDownload *au_bw_save_url(AuBrowserWindow *w, const char *url);
/* Adds a download (asking host.confirm_download first); handoff is a
 * page's transfer to continue (AuDownload.handoff) or 0. */
AuDownload *au_browser_download(AuBrowser *b, const char *url, const char *name, const char *mime, int64_t total,
                                uint32_t handoff);
void au_bw_home(AuBrowserWindow *w);
/* Adds the current page to the bookmarks, or removes it when it is
 * bookmarked already and toggle is set. Returns the new bookmark or
 * NULL. */
AuBookmark *au_bw_bookmark_page(AuBrowserWindow *w, bool toggle);
bool au_bw_is_bookmarked(AuBrowserWindow *w);
/* Adds url to the bookmarks (title, else the URL, as its name) unless it
 * is there already; returns the bookmark. */
AuBookmark *au_browser_bookmark_url(AuBrowser *b, const char *url, const char *title);
/* View Source: opens view-source: of the active page in a new tab
 * (file, http and https pages only). */
bool au_bw_can_view_source(AuBrowserWindow *w);
void au_bw_view_source(AuBrowserWindow *w);
/* Save Page As: the active page's source (au_page_source) and a file
 * name to suggest (from the URL, else the title, with ".html" when it
 * has no extension; HFS-safe, cap >= 128). */
bool au_bw_page_source(AuBrowserWindow *w, const char **data, size_t *len);
/* Whether the active page has a source to save (au_page_has_source). */
bool au_bw_has_page_source(AuBrowserWindow *w);
void au_bw_save_name(AuBrowserWindow *w, char *out, size_t cap);

/* ---- Selection and find (active tab) ---- */
bool au_bw_has_selection(AuBrowserWindow *w);
/* Appends the selected text to out; false when none. */
bool au_bw_selection_text(AuBrowserWindow *w, AuBuf *out);
void au_bw_select_all(AuBrowserWindow *w);
/* Finds text (remembered for au_bw_find_again) forward from the
 * selection; false when there is no match. */
bool au_bw_find(AuBrowserWindow *w, const char *text, bool case_sensitive);
/* Repeats the last find forward or backward; false without a match or
 * an earlier find. */
bool au_bw_find_again(AuBrowserWindow *w, bool forward);

/* ---- Text zoom (active tab) ----
 * dir > 0 zooms in a step, dir < 0 out, 0 back to 100%. The site's zoom
 * is remembered (prefs.zoom_sites) and applied when a tab next opens a
 * page of that site. */
void au_bw_zoom(AuBrowserWindow *w, int dir);
bool au_bw_can_zoom(AuBrowserWindow *w, int dir);
/* The remembered zoom for url's site (1 when none). */
float au_browser_site_zoom(const AuBrowser *b, const char *url);

/* ---- Address field ---- */
/* The text the field shows: the edit in progress, else the current URL
 * ("" for about:blank). */
const char *au_bw_field_text(AuBrowserWindow *w);
/* Records an edit (NULL ends editing and shows the URL again). */
void au_bw_set_field_text(AuBrowserWindow *w, const char *text);
void au_bw_set_field_focus(AuBrowserWindow *w, bool focused);
/* The user is typing in the field: it has the focus and holds an edit.
 * Navigation and tab switches move the focus to the page otherwise (see
 * AU_CHANGED_FOCUS_PAGE). */
bool au_bw_typing(const AuBrowserWindow *w);
/* Inline completion for typed text from history and bookmarks: the full
 * URL whose match key extends typed, or NULL. */
const char *au_bw_complete(AuBrowserWindow *w, const char *typed);
/* The address field's text after inline completion of typed (UTF-8) to
 * url: when url, with its scheme and "//" removed if typed has no scheme
 * and its leading "www." removed if typed does not start with one, is
 * longer than typed and starts with it (ASCII case ignored), out
 * receives typed followed by the rest of that key and the result is
 * true. Otherwise out is unchanged and the result is false. The host
 * selects the text after typed, so the next keystroke replaces it. */
bool au_complete_fill(const char *typed, const char *url, AuBuf *out);
/* au_bw_complete, then au_complete_fill. */
bool au_bw_complete_field(AuBrowserWindow *w, const char *typed, AuBuf *out);

/* ---- Geometry, painting, input ---- */
void au_bw_resize(AuBrowserWindow *w, int width, int height);
/* The shell moved the window (screen position of its content's top
 * left): remembered with the session. */
void au_bw_set_position(AuBrowserWindow *w, int x, int y);
void au_bw_set_active(AuBrowserWindow *w, bool active); /* window activation */
void au_bw_paint(AuBrowserWindow *w, AuCanvas *c, AuIRect clip);
/* Mouse events in window coordinates (page coordinates in native chrome
 * mode, where every point inside is the page). Returns the hit the event
 * was routed to, so the shell can take over parts it handles natively. */
AuHit au_bw_mouse(AuBrowserWindow *w, const AuEvent *ev);
/* Keys not taken by the address field: the page's focused element and
 * script first, then scrolling keys. */
bool au_bw_key(AuBrowserWindow *w, const AuEvent *ev);
/* A text field in the active page has the keyboard (the address field
 * does not): keys and the Edit menu go to it. cmd is AU_PAGE_EDIT_*;
 * see au_page_edit. */
bool au_bw_page_editing(AuBrowserWindow *w);
bool au_bw_page_can_edit(AuBrowserWindow *w, int cmd);
/* Window point (x, y) is over a text field in the page (I-beam cursor). */
bool au_bw_text_field_at(AuBrowserWindow *w, int x, int y);
bool au_bw_page_edit(AuBrowserWindow *w, int cmd, const char *text, size_t len, AuBuf *out);
void au_bw_scroll_to(AuBrowserWindow *w, int x, int y);
void au_bw_scroll_by(AuBrowserWindow *w, int dx, int dy);
/* The largest scroll offsets for the active tab (0 when it fits). */
void au_bw_scroll_max(AuBrowserWindow *w, int *max_x, int *max_y);
/* Runs page timers and the throbber, and shows a page's out-of-memory
 * notice (AuBrowserHost.notice) once per page shown. */
void au_bw_idle(AuBrowserWindow *w);
/* The out-of-memory notice's text for a page named page_name: why script
 * stopped and what to change (a Custom script memory of
 * au_script_oom_suggest_kb, or freeing memory). */
void au_script_oom_text(const AuScriptOom *o, const char *page_name, AuBuf *message, AuBuf *detail);
uint32_t au_script_oom_suggest_kb(uint32_t limit_kb);
/* The window title for the active tab. */
void au_bw_window_title(AuBrowserWindow *w, char *out, size_t cap);
/* The rectangle a hit part occupies (for repainting). */
AuIRect au_bw_hit_rect(AuBrowserWindow *w, AuHit h);

/* ---- Native chrome ----
 * What the painted chrome shows, for a port that shows it with its own
 * widgets (au_browser_window_new_native); they work in both modes. The
 * strings belong to the model and last until the next call into it. */
int au_bw_tab_count(const AuBrowserWindow *w);
/* The active tab's index, or -1 before the first tab. */
int au_bw_active_index(const AuBrowserWindow *w);
/* Tab i's label (its title, else its address, else "New Tab"), address,
 * loading state and progress, site icon (a 16 x 16 surface, or NULL for
 * the generic page icon) and whether it is unloaded. False when i is out
 * of range. */
bool au_bw_tab_info(AuBrowserWindow *w, int i, AuChromeTab *out);
/* Whether Back (delta -1) or Forward (delta 1) is enabled. */
bool au_bw_can_go(AuBrowserWindow *w, int delta);
/* The active tab is loading: the Reload button shows Stop. */
bool au_bw_loading(AuBrowserWindow *w);
/* The active tab's load progress, 0..1 (0 when not loading). */
float au_bw_progress(AuBrowserWindow *w);
AuSecurity au_bw_security(AuBrowserWindow *w);
/* The status bar's text: the link under the pointer or what the page
 * said, else, while loading, what the load is doing; "" for none. */
void au_bw_status_text(AuBrowserWindow *w, char *out, size_t cap);
/* "Loading, 40%" while the active tab loads, else "". */
void au_bw_progress_text(AuBrowserWindow *w, char *out, size_t cap);
/* Requests of the active page a blocklist refused. */
int au_bw_blocked_count(AuBrowserWindow *w);
/* The memory readout for the status bar's right end while View > Show
 * Memory Use is on: the active page's script, workers and decoded images
 * against their limits (au_page_memory_use), as
 * "Script 12.3 / 96 MB   Workers 2.1 MB (1 of 64 MB)   Images 8.0 / 64 MB";
 * "" when the preference is off or there is no tab. Refreshed about once
 * a second by au_bw_idle, which raises AU_CHANGED_MEMORY when it changes. */
void au_bw_memory_text(AuBrowserWindow *w, char *out, size_t cap);
/* The readout's text for m (used by au_bw_memory_text). */
struct AuPageMemory;
void au_memory_text(const struct AuPageMemory *m, char *out, size_t cap);
/* The active tab's scroll position (0, 0 without a tab). */
void au_bw_scroll_pos(AuBrowserWindow *w, int *x, int *y);

struct AuLayoutScrollBar;
/* Native inner scrollbars for overflow: auto/scroll containers on the page
 * (rects are already in window coordinates, clipped to w->layout.page). */
int au_bw_scrollbars(AuBrowserWindow *w, struct AuLayoutScrollBar *out, int max);
bool au_bw_scroll_container(AuBrowserWindow *w, uintptr_t id, bool horiz, int val);

/* What the painted chrome's controls do, for a port's own widgets. */
/* The New Tab button: a blank tab at the end, made active, with the
 * keyboard focus in the address field. */
AuTab *au_bw_open_new_tab(AuBrowserWindow *w);
/* The Reload button: Stop while the active tab loads, else reload
 * (bypass: fetch again past the cache, as Shift or Option does). */
void au_bw_reload_or_stop(AuBrowserWindow *w, bool bypass);
/* Does what a click on the painted part h does, with modifier keys mods
 * (AU_MOD_*): Command on Back or Forward opens the entry in a new tab,
 * Shift or Option on Reload bypasses the cache. Parts without an action
 * do nothing. */
void au_bw_press(AuBrowserWindow *w, AuHit h, uint32_t mods);
/* The pointer left the page: hover ends and a link's status text goes. */
void au_bw_mouse_leave(AuBrowserWindow *w);

/* ---- Session (open windows and tabs, for "restore last tabs") ----
 * File format:
 *     # Aura session 1
 *     window <width> <height> <active tab> <x> <y>
 *     tab <current entry>
 *     entry\t<url>\t<title>\t<scroll y>
 *     storage\t<storage key>\t<key>\t<value>...
 * Windows hold the tab lines that follow, tabs the entry lines and the
 * storage lines (the tab's sessionStorage, one line per origin, written
 * and limited by au_web_storage_ns_serialize; optional). The
 * window position (-1 -1 when not known) and the scroll position are
 * optional (older files lack them); for the current
 * entry it is where the tab is scrolled now. session_gen changes with
 * the windows, tabs and entries; scroll_gen with the scroll positions,
 * which the shell saves less often. */
#define AU_SESSION_STORAGE_LINES 64 /* storage lines read per tab */

typedef struct AuSessionTab {
    AuNavList nav;
    char **storage; /* the text of each storage line after "storage\t" */
    int nstorage;
} AuSessionTab;
typedef struct AuSessionWindow {
    int width, height, active;
    int x, y; /* the window's position, -1 when not known */
    AuSessionTab *tabs;
    int ntabs;
} AuSessionWindow;
typedef struct AuSession {
    AuSessionWindow *windows;
    int nwindows;
} AuSession;

void au_browser_session_serialize(const AuBrowser *b, AuBuf *out);
/* Returns false for a damaged file (what parsed is kept). */
bool au_session_parse(AuSession *s, const char *data, size_t len);
void au_session_free(AuSession *s);
/* Adds the session window's tabs to w (loading each tab's current
 * entry, scrolled to where it was) and activates its active tab. */
void au_bw_restore(AuBrowserWindow *w, const AuSessionWindow *sw);

#endif
