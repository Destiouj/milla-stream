/* Native H.264 decoder for Recordilla (AVCDecLib + built-in h264bsd fallback). */
#include "vid_dec.h"

#include "avcC_parse.h"
#include "core/core.h"
#include "h264bsd_decoder.h"
#include "h264bsd_util.h"

#include <stdlib.h>
#include <string.h>

#ifdef RECORDILLA_MACOS9
#include "avcdec.h"
#include <Multiverse.h>

typedef unsigned long (*AvcVersionFn)(void);
typedef long (*AvcInitFn)(const AVCDecCallbacks *cb, unsigned long flags, unsigned long *sp_mod16);
typedef AVCDecContext *(*AvcOpenFn)(const unsigned char *avcC, long avcC_len);
typedef long (*AvcDecodeSampleFn)(AVCDecContext *c, const unsigned char *data, long len, AVCDecPicture *pic);
typedef void (*AvcResetFn)(AVCDecContext *c);
typedef void (*AvcCloseFn)(AVCDecContext *c);
typedef long (*AvcSetSkipFn)(AVCDecContext *c, long skip_loop_filter, long skip_frame);

static struct {
    bool tried;
    bool ok;
    bool altivec;
    unsigned long ver;
    AvcVersionFn version;
    AvcInitFn init;
    AvcOpenFn open;
    AvcDecodeSampleFn decode_sample;
    AvcResetFn reset;
    AvcCloseFn close;
    AvcSetSkipFn set_skip;
} AVC;

static void *avc_alloc_16(void *opaque, unsigned long size)
{
    (void)opaque;
    if (size == 0)
        size = 16;
    /* 16-byte aligned wrapper storing raw base pointer right before returned addr */
    void *raw = malloc((size_t)size + 24u);
    if (!raw)
        return NULL;
    uintptr_t p = ((uintptr_t)raw + sizeof(void *) + 15u) & ~(uintptr_t)15u;
    ((void **)p)[-1] = raw;
    return (void *)p;
}

static void avc_free_16(void *opaque, void *ptr)
{
    (void)opaque;
    if (!ptr)
        return;
    void *raw = ((void **)ptr)[-1];
    free(raw);
}

static Ptr avc_sym(ConnectionID conn, const unsigned char *name)
{
    Ptr sym = NULL;
    SymClass cls;
    if (FindSymbol(conn, (ConstStr255Param)name, &sym, &cls) != noErr)
        return NULL;
    return sym;
}
#endif

void vid_dec_global_init(void)
{
#ifdef RECORDILLA_MACOS9
    if (AVC.tried)
        return;
    AVC.tried = true;

    long ppcf = 0;
    if (Gestalt('ppcf', &ppcf) == noErr && (ppcf & 1L) != 0)
        AVC.altivec = true;

    ConnectionID conn;
    Ptr main_addr = NULL;
    Str255 err;
    if (GetSharedLibrary((ConstStr63Param) "\pAVCDecLib", kPowerPCArch, kReferenceCFrag, &conn, &main_addr, err) !=
        noErr)
        return;

    AVC.version = (AvcVersionFn)avc_sym(conn, (const unsigned char *)"\pavcdec_version");
    AVC.init = (AvcInitFn)avc_sym(conn, (const unsigned char *)"\pavcdec_init");
    AVC.open = (AvcOpenFn)avc_sym(conn, (const unsigned char *)"\pavcdec_open");
    AVC.decode_sample = (AvcDecodeSampleFn)avc_sym(conn, (const unsigned char *)"\pavcdec_decode_sample");
    AVC.reset = (AvcResetFn)avc_sym(conn, (const unsigned char *)"\pavcdec_reset");
    AVC.close = (AvcCloseFn)avc_sym(conn, (const unsigned char *)"\pavcdec_close");
    AVC.set_skip = (AvcSetSkipFn)avc_sym(conn, (const unsigned char *)"\pavcdec_set_skip");

    if (!AVC.init || !AVC.open || !AVC.decode_sample || !AVC.reset || !AVC.close)
        return;

    AVCDecCallbacks cb;
    memset(&cb, 0, sizeof cb);
    cb.alloc = avc_alloc_16;
    cb.release = avc_free_16;
    unsigned long sp = 0;
    unsigned long flags = AVC.altivec ? AVCDEC_FLAG_ALTIVEC : 0UL;
    if (AVC.init(&cb, flags, &sp) != 0)
        return;

    AVC.ver = AVC.version ? AVC.version() : 0;
    AVC.ok = true;
#endif
}

bool vid_dec_has_avcdeclib(void)
{
#ifdef RECORDILLA_MACOS9
    return AVC.ok;
#else
    return false;
#endif
}

bool vid_dec_has_altivec(void)
{
#ifdef RECORDILLA_MACOS9
    return AVC.altivec;
#else
    return false;
#endif
}

struct VidDec {
    bool use_avc;
#ifdef RECORDILLA_MACOS9
    AVCDecContext *avc_ctx;
    AVCDecPicture avc_pic;
    int skip_loop;
    int skip_frame;
#endif

    /* Built-in h264bsd fallback state */
    storage_t *bsd;
    uint32_t nal_len_size;
    uint8_t *avcC_copy;
    size_t avcC_len;
    uint8_t *annexb_buf;
    size_t annexb_cap;
    int bsd_w;
    int bsd_h;
};

static bool bsd_feed_params(VidDec *vd)
{
    if (!vd->bsd || !vd->avcC_copy || vd->avcC_len < 7)
        return false;
    u32 len_sz = 4;
    const u8 *sps[8], *pps[8];
    u32 sps_sz[8], pps_sz[8];
    int nsps = 0, npps = 0;
    if (!AVCC_Parse(vd->avcC_copy, (u32)vd->avcC_len, &len_sz, sps, sps_sz, 8, &nsps, pps, pps_sz, 8, &npps))
        return false;
    vd->nal_len_size = len_sz;

    size_t need = 0;
    for (int i = 0; i < nsps; i++)
        need += 4u + sps_sz[i];
    for (int i = 0; i < npps; i++)
        need += 4u + pps_sz[i];
    if (need == 0)
        return false;
    uint8_t *tmp = au_alloc(need + 16u);
    size_t off = 0;
    for (int i = 0; i < nsps; i++)
        off += AVCC_WriteAnnexBUnit(sps[i], sps_sz[i], tmp + off, (u32)(need + 16u - off));
    for (int i = 0; i < npps; i++)
        off += AVCC_WriteAnnexBUnit(pps[i], pps_sz[i], tmp + off, (u32)(need + 16u - off));

    u8 *p = tmp;
    u32 rem = (u32)off;
    while (rem > 0) {
        u32 read_bytes = 0;
        u32 st = h264bsdDecode(vd->bsd, p, rem, 0, &read_bytes);
        if (st == H264BSD_HDRS_RDY) {
            vd->bsd_w = (int)h264bsdPicWidth(vd->bsd) * 16;
            vd->bsd_h = (int)h264bsdPicHeight(vd->bsd) * 16;
            u32 cx, cy, cw, ch, crop_flag = 0;
            h264bsdCroppingParams(vd->bsd, &crop_flag, &cx, &cw, &cy, &ch);
            if (crop_flag && cw > 0 && ch > 0) {
                vd->bsd_w = (int)cw;
                vd->bsd_h = (int)ch;
            }
        }
        if (read_bytes == 0 || read_bytes > rem)
            break;
        p += read_bytes;
        rem -= read_bytes;
    }
    au_free(tmp);
    return true;
}

VidDec *vid_dec_open(const uint8_t *avcC, size_t avcC_len)
{
    if (!avcC || avcC_len < 7)
        return NULL;

    VidDec *vd = au_calloc(sizeof *vd);

#ifdef RECORDILLA_MACOS9
    if (AVC.ok) {
        AVCDecContext *ctx = AVC.open(avcC, (long)avcC_len);
        if (ctx) {
            vd->use_avc = true;
            vd->avc_ctx = ctx;
            return vd;
        }
    }
#endif

    /* Fallback to built-in h264bsd (Baseline profile, zero external libs) */
    vd->bsd = h264bsdAlloc();
    if (!vd->bsd) {
        au_free(vd);
        return NULL;
    }
    if (h264bsdInit(vd->bsd, 0) != HANTRO_OK) {
        h264bsdFree(vd->bsd);
        au_free(vd);
        return NULL;
    }
    vd->avcC_copy = au_alloc(avcC_len);
    memcpy(vd->avcC_copy, avcC, avcC_len);
    vd->avcC_len = avcC_len;
    if (!bsd_feed_params(vd)) {
        h264bsdShutdown(vd->bsd);
        h264bsdFree(vd->bsd);
        au_free(vd->avcC_copy);
        au_free(vd);
        return NULL;
    }
    return vd;
}

void vid_dec_close(VidDec *vd)
{
    if (!vd)
        return;
#ifdef RECORDILLA_MACOS9
    if (vd->use_avc && vd->avc_ctx && AVC.close)
        AVC.close(vd->avc_ctx);
#endif
    if (vd->bsd) {
        h264bsdShutdown(vd->bsd);
        h264bsdFree(vd->bsd);
    }
    au_free(vd->avcC_copy);
    au_free(vd->annexb_buf);
    au_free(vd);
}

void vid_dec_reset(VidDec *vd)
{
    if (!vd)
        return;
#ifdef RECORDILLA_MACOS9
    if (vd->use_avc && vd->avc_ctx && AVC.reset) {
        AVC.reset(vd->avc_ctx);
        return;
    }
#endif
    if (vd->bsd) {
        h264bsdShutdown(vd->bsd);
        h264bsdFree(vd->bsd);
        vd->bsd = h264bsdAlloc();
        if (vd->bsd && h264bsdInit(vd->bsd, 0) == HANTRO_OK)
            bsd_feed_params(vd);
    }
}

void vid_dec_set_skip(VidDec *vd, int skip_loop, int skip_frame)
{
    if (!vd)
        return;
#ifdef RECORDILLA_MACOS9
    if (vd->use_avc && vd->avc_ctx && AVC.set_skip) {
        if (vd->skip_loop != skip_loop || vd->skip_frame != skip_frame) {
            vd->skip_loop = skip_loop;
            vd->skip_frame = skip_frame;
            AVC.set_skip(vd->avc_ctx, (long)skip_loop, (long)skip_frame);
        }
    }
#else
    (void)skip_loop;
    (void)skip_frame;
#endif
}

int vid_dec_decode(VidDec *vd, const uint8_t *sample, size_t sample_len, VidFrame *out_frame)
{
    if (!vd || !sample || sample_len == 0 || !out_frame)
        return -1;

#ifdef RECORDILLA_MACOS9
    if (vd->use_avc && vd->avc_ctx) {
        long rc = AVC.decode_sample(vd->avc_ctx, sample, (long)sample_len, &vd->avc_pic);
        if (rc == 1 && vd->avc_pic.plane[0] && vd->avc_pic.width > 0 && vd->avc_pic.height > 0) {
            out_frame->y = vd->avc_pic.plane[0];
            out_frame->u = vd->avc_pic.plane[1];
            out_frame->v = vd->avc_pic.plane[2];
            out_frame->y_stride = (int)vd->avc_pic.stride[0];
            out_frame->uv_stride = (int)vd->avc_pic.stride[1];
            out_frame->width = (int)vd->avc_pic.width;
            out_frame->height = (int)vd->avc_pic.height;
            return 1;
        }
        return (int)rc;
    }
#endif

    if (!vd->bsd)
        return -1;

    u32 need = AVCC_WorstCaseAnnexBSize((u32)sample_len) + 32u;
    if (need > vd->annexb_cap) {
        au_free(vd->annexb_buf);
        vd->annexb_buf = au_alloc(need);
        vd->annexb_cap = need;
    }
    u32 alen = AVCC_ConvertSampleToAnnexB(sample, (u32)sample_len, vd->nal_len_size, vd->annexb_buf, (u32)vd->annexb_cap);
    if (alen == 0)
        return 0;

    int got_pic = 0;
    u8 *p = vd->annexb_buf;
    u32 rem = alen;
    while (rem > 0) {
        u32 read_bytes = 0;
        u32 st = h264bsdDecode(vd->bsd, p, rem, 0, &read_bytes);
        if (st == H264BSD_HDRS_RDY) {
            vd->bsd_w = (int)h264bsdPicWidth(vd->bsd) * 16;
            vd->bsd_h = (int)h264bsdPicHeight(vd->bsd) * 16;
            u32 cx, cy, cw, ch, crop_flag = 0;
            h264bsdCroppingParams(vd->bsd, &crop_flag, &cx, &cw, &cy, &ch);
            if (crop_flag && cw > 0 && ch > 0) {
                vd->bsd_w = (int)cw;
                vd->bsd_h = (int)ch;
            }
        } else if (st == H264BSD_PIC_RDY) {
            u32 pic_id = 0, is_idr = 0, num_err = 0;
            u8 *yuv = h264bsdNextOutputPicture(vd->bsd, &pic_id, &is_idr, &num_err);
            if (yuv) {
                int mw = (int)h264bsdPicWidth(vd->bsd) * 16;
                int mh = (int)h264bsdPicHeight(vd->bsd) * 16;
                int ysz = mw * mh;
                int uvsz = (mw / 2) * (mh / 2);
                out_frame->y = yuv;
                out_frame->u = yuv + ysz;
                out_frame->v = yuv + ysz + uvsz;
                out_frame->y_stride = mw;
                out_frame->uv_stride = mw / 2;
                out_frame->width = (vd->bsd_w > 0 && vd->bsd_w <= mw) ? vd->bsd_w : mw;
                out_frame->height = (vd->bsd_h > 0 && vd->bsd_h <= mh) ? vd->bsd_h : mh;
                got_pic = 1;
            }
        } else if (st == H264BSD_ERROR || st == H264BSD_PARAM_SET_ERROR || st == H264BSD_MEMALLOC_ERROR) {
            return -1;
        }
        if (read_bytes == 0 || read_bytes > rem)
            break;
        p += read_bytes;
        rem -= read_bytes;
    }
    return got_pic;
}

const char *vid_dec_backend_name(const VidDec *vd)
{
    if (!vd)
        return "none";
#ifdef RECORDILLA_MACOS9
    if (vd->use_avc)
        return AVC.altivec ? "AVCDecLib (AltiVec)" : "AVCDecLib (G3)";
#endif
    return "h264bsd (built-in)";
}
