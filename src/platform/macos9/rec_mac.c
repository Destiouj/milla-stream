/* Recordilla ('RCDL') Apple Event IPC client for Milla on Mac OS 9. */
#include "rec_mac.h"

#include "core/core.h"
#include "mac.h"
#include "media/hls.h"

#include <Multiverse.h>
#include <stdio.h>
#include <string.h>

enum {
    kRecCreator = 'RCDL',
    kRecAEClass = 'RCDL',
    kRecAEPlay = 'PLAY',
    kRecAEStop = 'STOP',
    kRecKeyUserAgent = 'USAG',
    kRecKeyTitle = 'TITL',
    kRecKeyFlags = 'FLAG'
};

static bool g_have_cached_spec = false;
static FSSpec g_cached_spec;
static char g_last_url[1024];
static unsigned long g_last_ticks = 0;

static bool ci_has_suffix(const char *url, const char *ext)
{
    if (!url || !ext)
        return false;
    const char *end = url;
    while (*end && *end != '?' && *end != '#')
        end++;
    size_t el = strlen(ext);
    size_t ul = (size_t)(end - url);
    if (ul < el)
        return false;
    return au_ieq(end - el, el, ext, el);
}

static bool ci_contains(const char *s, const char *needle)
{
    if (!s || !needle || !needle[0])
        return false;
    size_t sl = strlen(s);
    size_t nl = strlen(needle);
    if (sl < nl)
        return false;
    for (size_t i = 0; i <= sl - nl; i++) {
        if (au_ieq(s + i, nl, needle, nl))
            return true;
    }
    return false;
}

bool mac_rec_supports_url(const char *url)
{
    if (!url || !url[0])
        return false;
    size_t len = strlen(url);
    bool is_http = (len >= 7 && au_ieq(url, 7, "http://", 7)) ||
                   (len >= 8 && au_ieq(url, 8, "https://", 8));
    if (!is_http)
        return false;
    /* Recordilla natively streams H.264 + AAC + Opus inside MP4/M4V/MOV/M4A/DASH
     * and WebM containers over HTTP/HTTPS with zero full-file download.
     * Keep HLS (.m3u8) and MP3/WAV/AIFF (e.g. Spotify previews) on QuickTime. */
    if (au_hls_is_playlist(NULL, url))
        return false;
    if (ci_has_suffix(url, ".mp3") || ci_has_suffix(url, ".wav") || ci_has_suffix(url, ".aif") ||
        ci_has_suffix(url, ".aiff") || ci_has_suffix(url, ".ogg"))
        return false;
    if (ci_contains(url, "mp3-preview") || ci_contains(url, "scdn.co/"))
        return false;
    return true;
}

static bool find_running_recordilla(ProcessSerialNumber *out)
{
    ProcessSerialNumber psn = {0, 0};
    ProcessInfoRec info;
    while (GetNextProcess(&psn) == noErr) {
        memset(&info, 0, sizeof info);
        info.processInfoLength = sizeof info;
        if (GetProcessInformation(&psn, &info) == noErr && info.processSignature == kRecCreator) {
            if (out)
                *out = psn;
            return true;
        }
    }
    return false;
}

static bool scan_dir_for_recordilla(short vref, long dir_id, int depth, FSSpec *out)
{
    long subdirs[32];
    int nsub = 0;
    for (short idx = 1; idx <= 256; idx++) {
        CInfoPBRec pb;
        Str255 name;
        memset(&pb, 0, sizeof pb);
        pb.hFileInfo.ioNamePtr = name;
        pb.hFileInfo.ioVRefNum = vref;
        pb.hFileInfo.ioDirID = dir_id;
        pb.hFileInfo.ioFDirIndex = idx;
        if (PBGetCatInfoSync(&pb) != noErr)
            break;
        if ((pb.hFileInfo.ioFlAttrib & 0x10) != 0) {
            if (depth > 0 && nsub < 32)
                subdirs[nsub++] = pb.dirInfo.ioDrDirID;
            continue;
        }
        if (pb.hFileInfo.ioFlFndrInfo.fdType == 'APPL' && pb.hFileInfo.ioFlFndrInfo.fdCreator == kRecCreator) {
            if (FSMakeFSSpec(vref, dir_id, name, out) == noErr)
                return true;
        }
    }
    for (int i = 0; i < nsub; i++) {
        if (scan_dir_for_recordilla(vref, subdirs[i], depth - 1, out))
            return true;
    }
    return false;
}

static bool find_subdir_id(short vref, long parent_id, const unsigned char *pname, long *out_id)
{
    CInfoPBRec pb;
    Str255 name;
    memcpy(name, pname, (size_t)pname[0] + 1u);
    memset(&pb, 0, sizeof pb);
    pb.dirInfo.ioNamePtr = name;
    pb.dirInfo.ioVRefNum = vref;
    pb.dirInfo.ioDrDirID = parent_id;
    pb.dirInfo.ioFDirIndex = 0;
    if (PBGetCatInfoSync(&pb) == noErr && (pb.dirInfo.ioFlAttrib & 0x10) != 0) {
        *out_id = pb.dirInfo.ioDrDirID;
        return true;
    }
    return false;
}

static bool cache_found(const FSSpec *spec, FSSpec *out)
{
    g_cached_spec = *spec;
    g_have_cached_spec = true;
    *out = *spec;
    return true;
}

static bool find_recordilla_on_disk(FSSpec *out)
{
    if (g_have_cached_spec) {
        FInfo fi;
        if (FSpGetFInfo(&g_cached_spec, &fi) == noErr && fi.fdCreator == kRecCreator) {
            *out = g_cached_spec;
            return true;
        }
        g_have_cached_spec = false;
    }

    FSSpec found;

    /* 1. Same folder as Milla (and Milla's parent folder) */
    ProcessSerialNumber cur;
    if (GetCurrentProcess(&cur) == noErr) {
        FSSpec self_spec;
        ProcessInfoRec info;
        memset(&info, 0, sizeof info);
        info.processInfoLength = sizeof info;
        info.processAppSpec = &self_spec;
        if (GetProcessInformation(&cur, &info) == noErr) {
            if (scan_dir_for_recordilla(self_spec.vRefNum, self_spec.parID, 1, &found))
                return cache_found(&found, out);
            CInfoPBRec pb;
            memset(&pb, 0, sizeof pb);
            pb.dirInfo.ioVRefNum = self_spec.vRefNum;
            pb.dirInfo.ioDrDirID = self_spec.parID;
            pb.dirInfo.ioFDirIndex = -1;
            if (PBGetCatInfoSync(&pb) == noErr && pb.dirInfo.ioDrParID != self_spec.parID) {
                if (scan_dir_for_recordilla(self_spec.vRefNum, pb.dirInfo.ioDrParID, 1, &found))
                    return cache_found(&found, out);
            }
        }
    }

    /* 2. Milla's download folder (including StuffIt-created subfolders) */
    short dvref = 0;
    long ddir = 0;
    if (g_browser && mac_download_folder(&dvref, &ddir)) {
        if (scan_dir_for_recordilla(dvref, ddir, 1, &found))
            return cache_found(&found, out);
    }

    /* 3. Desktop, boot volume root, and Applications folders */
    short vref = 0;
    long dir = 0;
    if (FindFolder(-32768, 'desk', false, &vref, &dir) == noErr) {
        if (scan_dir_for_recordilla(vref, dir, 1, &found))
            return cache_found(&found, out);
        if (scan_dir_for_recordilla(vref, 2, 0, &found))
            return cache_found(&found, out);
        long app_dir = 0;
        if (find_subdir_id(vref, 2, (const unsigned char *)"\pApplications (Mac OS 9)", &app_dir) &&
            scan_dir_for_recordilla(vref, app_dir, 1, &found))
            return cache_found(&found, out);
        if (find_subdir_id(vref, 2, (const unsigned char *)"\pApplications", &app_dir) &&
            scan_dir_for_recordilla(vref, app_dir, 1, &found))
            return cache_found(&found, out);
    }
    return false;
}

static bool ensure_recordilla_running(ProcessSerialNumber *out_psn)
{
    if (find_running_recordilla(out_psn))
        return true;

    FSSpec spec;
    if (!find_recordilla_on_disk(&spec))
        return false;

    LaunchParamBlockRec lp;
    memset(&lp, 0, sizeof lp);
    lp.launchBlockID = extendedBlock;
    lp.launchEPBLength = extendedBlockLen;
    /* launchContinue | launchNoFileFlags (0x0800) | launchDontSwitch (0x0200) */
    lp.launchControlFlags = (LaunchFlags)(launchContinue | 0x0800 | 0x0200);
    lp.launchAppSpec = &spec;
    if (LaunchApplication(&lp) != noErr)
        return false;

    /* Give Recordilla a brief window to install its Apple Event handlers */
    unsigned long start = TickCount();
    while ((TickCount() - start) < 45UL) {
        EventRecord dummy;
        (void)EventAvail(0, &dummy);
    }
    if (find_running_recordilla(out_psn))
        return true;
    *out_psn = lp.launchProcessSN;
    return true;
}

static void put_ae_str(AppleEvent *ev, AEKeyword kw, const char *s)
{
    if (!s || !s[0])
        return;
    (void)AEPutParamPtr(ev, kw, typeChar, s, (Size)strlen(s));
}

bool mac_rec_available(void)
{
    ProcessSerialNumber psn;
    if (find_running_recordilla(&psn))
        return true;
    FSSpec spec;
    return find_recordilla_on_disk(&spec);
}

bool mac_rec_play(const char *url, const char *user_agent, const char *title, bool audio_only)
{
    if (!url || !url[0])
        return false;

    /* Deduplicate rapid duplicate JS play() triggers for the same URL. */
    unsigned long now = TickCount();
    if (g_last_url[0] && strcmp(g_last_url, url) == 0 && (now - g_last_ticks) < 120UL)
        return true;

    ProcessSerialNumber psn;
    if (!ensure_recordilla_running(&psn))
        return false;

    AEAddressDesc target;
    if (AECreateDesc(typeProcessSerialNumber, &psn, sizeof psn, &target) != noErr)
        return false;

    AppleEvent ev, reply;
    OSErr err = AECreateAppleEvent(kRecAEClass, kRecAEPlay, &target, kAutoGenerateReturnID, kAnyTransactionID, &ev);
    AEDisposeDesc(&target);
    if (err != noErr)
        return false;

    put_ae_str(&ev, keyDirectObject, url);
    if (user_agent && user_agent[0])
        put_ae_str(&ev, kRecKeyUserAgent, user_agent);
    if (title && title[0])
        put_ae_str(&ev, kRecKeyTitle, title);
    if (audio_only)
        put_ae_str(&ev, kRecKeyFlags, "a");

    err = AESend(&ev, &reply, kAENoReply, kAENormalPriority, kAEDefaultTimeout, NULL, NULL);
    AEDisposeDesc(&ev);
    if (err != noErr)
        return false;

    size_t ulen = strlen(url);
    if (ulen < sizeof g_last_url) {
        memcpy(g_last_url, url, ulen + 1u);
        g_last_ticks = now;
    } else {
        g_last_url[0] = 0;
    }

    (void)SetFrontProcess(&psn);
    return true;
}

void mac_rec_stop(void)
{
    g_last_url[0] = 0;
    ProcessSerialNumber psn;
    if (!find_running_recordilla(&psn))
        return;
    AEAddressDesc target;
    if (AECreateDesc(typeProcessSerialNumber, &psn, sizeof psn, &target) != noErr)
        return;
    AppleEvent ev, reply;
    if (AECreateAppleEvent(kRecAEClass, kRecAEStop, &target, kAutoGenerateReturnID, kAnyTransactionID, &ev) == noErr) {
        (void)AESend(&ev, &reply, kAENoReply, kAENormalPriority, kAEDefaultTimeout, NULL, NULL);
        AEDisposeDesc(&ev);
    }
    AEDisposeDesc(&target);
}
