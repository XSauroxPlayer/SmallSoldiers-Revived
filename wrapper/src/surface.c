/* IDirectDrawSurface (1, 2, 3) and IDirect3DTexture (1, 2): surfaces live in system memory. */
#include "dd.h"
#include "gpu.h"

#define TEXT_OVERLAY_CALLER 0x403EE7  /* return address of the GetDC call in FUN_00403ed0 */
#include <stdlib.h>
#include <intrin.h>

#define SURF(p) CONTAINER(p, Surface, dds)
#define TEX2(p) CONTAINER(p, Surface, tex2)
#define TEX1(p) CONTAINER(p, Surface, tex1)

/* ---- texture handles ---- */

#define MAX_TEXTURES 8192
static Surface *g_textures[MAX_TEXTURES];

Surface *texture_from_handle(DWORD h)
{
    return h && h < MAX_TEXTURES ? g_textures[h] : NULL;
}

void texture_set_handle(Surface *s, DWORD h)
{
    s->tex_handle = h;
    if (h && h < MAX_TEXTURES) g_textures[h] = s;
}

static DWORD texture_handle(Surface *s)
{
    if (!s->tex_handle) {
        for (DWORD i = 1; i < MAX_TEXTURES; i++)
            if (!g_textures[i]) {
                g_textures[i] = s;
                s->tex_handle = i;
                break;
            }
        if (!s->tex_handle) log_line("out of texture handles");
    }
    return s->tex_handle;
}

/* ---- memory ---- */

static void buffer_alloc(Surface *s)
{
    struct { BITMAPINFOHEADER h; DWORD masks_or_colors[256]; } bi;
    memset(&bi, 0, sizeof bi);
    bi.h.biSize = sizeof bi.h;
    bi.h.biWidth = s->w;
    bi.h.biHeight = -s->h;
    bi.h.biPlanes = 1;
    bi.h.biBitCount = (WORD)s->bpp;
    if (s->bpp == 16) {
        bi.h.biCompression = BI_BITFIELDS;
        bi.masks_or_colors[0] = s->pf.dwRBitMask;
        bi.masks_or_colors[1] = s->pf.dwGBitMask;
        bi.masks_or_colors[2] = s->pf.dwBBitMask;
    } else if (s->bpp == 8) {
        for (int i = 0; i < 256; i++) bi.masks_or_colors[i] = i * 0x010101;
        bi.h.biClrUsed = 256;
    }
    void *bits = NULL;
    s->buf.dib = CreateDIBSection(NULL, (BITMAPINFO *)&bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!s->buf.dib) {
        log_line("CreateDIBSection %dx%dx%d failed (%lu): using plain memory", s->w, s->h, s->bpp, GetLastError());
        bits = calloc(s->pitch, s->h);
    }
    s->buf.bits = bits;
}

/* ---- high-resolution 3D ---- */

int g_render_scale = 1;

static void free_hires(Buffer *b)
{
    if (b->hi_dc) {
        SelectObject(b->hi_dc, b->hi_old_bmp);
        DeleteDC(b->hi_dc);
    }
    if (b->hi_dib) DeleteObject(b->hi_dib);
    b->hi = NULL;
    b->hi_dib = NULL;
    b->hi_dc = NULL;
    b->hi_k = 0;
    b->hi_live = FALSE;
}

int surface_hires(Surface *s)
{
    int k = g_render_scale;
    if (k < 2 || !(s->caps & DDSCAPS_3DDEVICE) || s->bpp != 16 || !s->buf.bits) return 1;
    Buffer *b = &s->buf;
    if (b->hi_k != k) {
        raster_flush();
        free_hires(b);
        struct { BITMAPINFOHEADER h; DWORD masks[3]; } bi = { { sizeof bi.h, s->w * k, -s->h * k, 1, 16, BI_BITFIELDS } };
        bi.masks[0] = 0xF800;
        bi.masks[1] = 0x07E0;
        bi.masks[2] = 0x001F;
        void *bits = NULL;
        b->hi_dib = CreateDIBSection(NULL, (BITMAPINFO *)&bi, DIB_RGB_COLORS, &bits, NULL, 0);
        if (!b->hi_dib) {
            log_line("high-resolution buffer %dx%d failed: 3D stays at %dx%d", s->w * k, s->h * k, s->w, s->h);
            return 1;
        }
        b->hi = bits;
        b->hi_k = k;
        b->hi_live = FALSE;
    }
    if (!b->hi_live) { /* the low-res picture is current: enlarge it */
        int hw = s->w * k;
        for (int y = 0; y < s->h; y++) {
            const WORD *src = (const WORD *)(b->bits + y * s->pitch);
            WORD *dst = b->hi + (size_t)y * k * hw;
            for (int x = 0; x < s->w; x++)
                for (int i = 0; i < k; i++) dst[x * k + i] = src[x];
            for (int i = 1; i < k; i++) memcpy(dst + i * hw, dst, hw * 2);
        }
        b->hi_live = TRUE;
    }
    return k;
}

WORD *surface_hires_z(Surface *z, int k)
{
    if (z->hi_zk != k) {
        free(z->hi_z);
        size_t n = (size_t)z->w * k * z->h * k;
        z->hi_z = malloc(n * 2);
        for (size_t i = 0; i < n; i++) z->hi_z[i] = 0xFFFF;
        z->hi_zk = k;
    }
    return z->hi_z;
}

void surface_lowres(Surface *s)
{
    Buffer *b = &s->buf;
    if (b->gpu_live) gpu_to_cpu(s);
    if (!b->hi_live) return;
    int k = b->hi_k, hw = s->w * k, n = k * k;
    for (int y = 0; y < s->h; y++) {
        WORD *dst = (WORD *)(b->bits + y * s->pitch);
        for (int x = 0; x < s->w; x++) {
            int r = 0, g = 0, bl = 0;
            for (int j = 0; j < k; j++) {
                const WORD *p = b->hi + (size_t)(y * k + j) * hw + x * k;
                for (int i = 0; i < k; i++) {
                    r += p[i] >> 11;
                    g += (p[i] >> 5) & 63;
                    bl += p[i] & 31;
                }
            }
            dst[x] = (WORD)((r / n) << 11 | (g / n) << 5 | (bl / n));
        }
    }
    b->hi_live = FALSE;
}

static void buffer_free(Buffer *b)
{
    free_hires(b);
    gpu_free_buffer(b);
    if (b->dc) {
        SelectObject(b->dc, b->old_bmp);
        DeleteDC(b->dc);
    }
    if (b->dib) DeleteObject(b->dib);
    else free(b->bits);
    memset(b, 0, sizeof *b);
}

static BYTE *pixel_ptr(Surface *s, int x, int y)
{
    BYTE *base = s->zbits ? (BYTE *)s->zbits : s->buf.bits;
    return base + y * s->pitch + x * (s->bpp / 8);
}

/* ---- creation and lifetime ---- */

static const void *const surf_vtbl[40];
static const void *const tex2_vtbl[6];
static const void *const tex1_vtbl[8];

const void *const *surface_vtbl(void) { return surf_vtbl; }

Surface *surface_from(void *iface)
{
    return iface && ((Iface *)iface)->vtbl == surf_vtbl ? SURF(iface) : NULL;
}

Surface *surface_from_tex2(void *iface)
{
    return iface && ((Iface *)iface)->vtbl == tex2_vtbl ? TEX2(iface) : NULL;
}

static Surface *surface_new(DDraw *dd, int w, int h, DWORD caps, const DDPIXELFORMAT *pf)
{
    Surface *s = calloc(1, sizeof *s);
    s->dds.vtbl = surf_vtbl;
    s->tex2.vtbl = tex2_vtbl;
    s->tex1.vtbl = tex1_vtbl;
    s->ref = 1;
    s->dd = dd;
    s->w = w > 0 ? w : 1;
    s->h = h > 0 ? h : 1;
    s->caps = caps;
    if (pf && pf->dwSize) {
        s->pf = *pf;
    } else {
        s->pf.dwSize = sizeof s->pf;
        s->pf.dwFlags = DDPF_RGB;
        s->pf.dwRGBBitCount = 16;
        s->pf.dwRBitMask = 0xF800;
        s->pf.dwGBitMask = 0x07E0;
        s->pf.dwBBitMask = 0x001F;
    }
    if (caps & DDSCAPS_ZBUFFER) {
        s->pf.dwFlags = DDPF_ZBUFFER;
        s->pf.dwZBufferBitDepth = 16;
        s->bpp = 16;
        s->pitch = s->w * 2;
        s->zbits = calloc(s->pitch, s->h);
        return s;
    }
    s->bpp = (s->pf.dwFlags & DDPF_PALETTEINDEXED8) ? 8 : s->pf.dwRGBBitCount ? (int)s->pf.dwRGBBitCount : 16;
    s->pitch = ((s->w * s->bpp / 8) + 3) & ~3;
    buffer_alloc(s);
    return s;
}

HRESULT surface_create(DDraw *dd, const DDSURFACEDESC *sd, Surface **out)
{
    DWORD caps = (sd->dwFlags & DDSD_CAPS) ? sd->ddsCaps.dwCaps : 0;
    const DDPIXELFORMAT *pf = (sd->dwFlags & DDSD_PIXELFORMAT) ? &sd->ddpfPixelFormat : NULL;
    int w = (sd->dwFlags & DDSD_WIDTH) ? (int)sd->dwWidth : 0;
    int h = (sd->dwFlags & DDSD_HEIGHT) ? (int)sd->dwHeight : 0;

    if (caps & DDSCAPS_ZBUFFER) pf = NULL;
    if (!(caps & (DDSCAPS_SYSTEMMEMORY | DDSCAPS_VIDEOMEMORY))) caps |= DDSCAPS_VIDEOMEMORY | DDSCAPS_LOCALVIDMEM;

    if (caps & DDSCAPS_PRIMARYSURFACE) {
        w = dd->width ? dd->width : 640;
        h = dd->height ? dd->height : 480;
        Surface *p = surface_new(dd, w, h, caps | DDSCAPS_FRONTBUFFER | DDSCAPS_VISIBLE, NULL);
        if ((sd->dwFlags & DDSD_BACKBUFFERCOUNT) && sd->dwBackBufferCount) {
            if (sd->dwBackBufferCount > 1) log_once("%lu back buffers requested: using 1", sd->dwBackBufferCount);
            DWORD bcaps = (caps & ~(DDSCAPS_PRIMARYSURFACE | DDSCAPS_FRONTBUFFER | DDSCAPS_VISIBLE)) | DDSCAPS_BACKBUFFER;
            p->back = surface_new(dd, w, h, bcaps, NULL);
            p->back->chain_owner = p;
        }
        dd->primary = p;
        *out = p;
        return DD_OK;
    }
    if (!w || !h) return DDERR_INVALIDPARAMS;
    if (pf && !(pf->dwFlags & (DDPF_RGB | DDPF_PALETTEINDEXED8))) {
        log_line("unsupported pixel format flags 0x%lx", pf->dwFlags);
        return DDERR_INVALIDPIXELFORMAT;
    }
    *out = surface_new(dd, w, h, caps, pf);
    return DD_OK;
}

void surface_addref(Surface *s) { InterlockedIncrement(&s->ref); }

void surface_release(Surface *s)
{
    if (InterlockedDecrement(&s->ref)) return;
    raster_flush();
    gpu_free_surface(s);
    if (s->back) surface_release(s->back);
    if (s->zbuffer) surface_release(s->zbuffer);
    if (s->pal) palette_release(s->pal);
    if (s->clipper) clipper_release(s->clipper);
    if (s->dd && s->dd->primary == s) s->dd->primary = NULL;
    if (s->tex_handle) g_textures[s->tex_handle] = NULL;
    buffer_free(&s->buf);
    free(s->zbits);
    free(s->hi_z);
    free(s->tex_argb);
    free(s->tex_keyed);
    free(s);
}

/* ---- descriptions ---- */

static void fill_desc(Surface *s, DDSURFACEDESC *sd)
{
    DWORD size = sd->dwSize ? sd->dwSize : sizeof *sd;
    memset(sd, 0, size);
    sd->dwSize = size;
    sd->dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PITCH | DDSD_PIXELFORMAT;
    sd->dwWidth = s->w;
    sd->dwHeight = s->h;
    sd->lPitch = s->pitch;
    sd->ddpfPixelFormat = s->pf;
    sd->ddsCaps.dwCaps = s->caps;
    if (s->back) {
        sd->dwFlags |= DDSD_BACKBUFFERCOUNT;
        sd->dwBackBufferCount = 1;
    }
    if (s->zbits) {
        sd->dwFlags |= DDSD_ZBUFFERBITDEPTH;
        sd->dwMipMapCount = 16; /* union with dwZBufferBitDepth */
    }
    if (s->ck_flags & DDCKEY_SRCBLT) {
        sd->dwFlags |= DDSD_CKSRCBLT;
        sd->ddckCKSrcBlt = s->ck_src;
    }
    if (s->ck_flags & DDCKEY_DESTBLT) {
        sd->dwFlags |= DDSD_CKDESTBLT;
        sd->ddckCKDestBlt = s->ck_dst;
    }
}

static BOOL is_front(Surface *s) { return s->dd && s->dd->primary == s; }

/* ---- blits ---- */

static BOOL clip_rect(RECT *r, int w, int h)
{
    if (r->left < 0) r->left = 0;
    if (r->top < 0) r->top = 0;
    if (r->right > w) r->right = w;
    if (r->bottom > h) r->bottom = h;
    return r->left < r->right && r->top < r->bottom;
}

static void fill(Surface *s, RECT r, DWORD color)
{
    if (!clip_rect(&r, s->w, s->h)) return;
    int bpp = s->bpp / 8;
    for (int y = r.top; y < r.bottom; y++) {
        BYTE *p = pixel_ptr(s, r.left, y);
        int n = r.right - r.left;
        if (bpp == 2) { WORD *q = (WORD *)p; while (n--) *q++ = (WORD)color; }
        else if (bpp == 4) { DWORD *q = (DWORD *)p; while (n--) *q++ = color; }
        else memset(p, (BYTE)color, n);
    }
}

static DWORD read_px(const BYTE *p, int bpp) { return bpp == 2 ? *(const WORD *)p : bpp == 4 ? *(const DWORD *)p : *p; }
static void write_px(BYTE *p, int bpp, DWORD v)
{
    if (bpp == 2) *(WORD *)p = (WORD)v;
    else if (bpp == 4) *(DWORD *)p = v;
    else *p = (BYTE)v;
}

/* Copies src rect to dst rect (stretching with nearest sampling), skipping src pixels in [key_lo, key_hi]
   when use_key. Both surfaces must have the same depth. */
static void copy(Surface *dst, RECT dr, Surface *src, RECT sr, BOOL use_key, DWORD key_lo, DWORD key_hi)
{
    int dw = dr.right - dr.left, dh = dr.bottom - dr.top, sw = sr.right - sr.left, sh = sr.bottom - sr.top;
    if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return;
    int bpp = dst->bpp / 8;
    BOOL same_size = dw == sw && dh == sh;
    BOOL overlap = dst == src;
    BYTE *tmp = NULL;
    if (overlap) { /* copy the source area first */
        tmp = malloc(sw * sh * bpp);
        for (int y = 0; y < sh; y++) memcpy(tmp + y * sw * bpp, pixel_ptr(src, sr.left, sr.top + y), sw * bpp);
    }
    for (int y = 0; y < dh; y++) {
        int dy = dr.top + y;
        if (dy < 0 || dy >= dst->h) continue;
        int sy = same_size ? y : (int)((long long)y * sh / dh);
        const BYTE *srow = overlap ? tmp + sy * sw * bpp : pixel_ptr(src, sr.left, sr.top + sy);
        BYTE *drow = pixel_ptr(dst, 0, dy);
        if (same_size && !use_key && dr.left >= 0 && dr.right <= dst->w) {
            memcpy(drow + dr.left * bpp, srow, dw * bpp);
            continue;
        }
        for (int x = 0; x < dw; x++) {
            int dx = dr.left + x;
            if (dx < 0 || dx >= dst->w) continue;
            int sx = same_size ? x : (int)((long long)x * sw / dw);
            DWORD v = read_px(srow + sx * bpp, bpp);
            if (use_key && v >= key_lo && v <= key_hi) continue;
            write_px(drow + dx * bpp, bpp, v);
        }
    }
    free(tmp);
}

static HRESULT do_blt(Surface *dst, RECT *dst_rect, Surface *src, RECT *src_rect, DWORD flags, DDBLTFX *fx)
{
    raster_flush();
    g_stat_blts++;
    stat_2d_write(dst);
    RECT dr = { 0, 0, dst->w, dst->h };
    if (dst_rect) dr = *dst_rect;
    surface_lowres(dst);
    if (src) surface_lowres(src);
    if (flags & DDBLT_COLORFILL) {
        fill(dst, dr, fx ? fx->dwFillColor : 0);
    } else if (flags & DDBLT_DEPTHFILL) {
        fill(dst, dr, fx ? fx->dwFillDepth : 0xFFFF);
        gpu_clear_depth(dst);
        if (dst->hi_z) { /* the same rect of the high-resolution z-buffer */
            int k = dst->hi_zk, hw = dst->w * k;
            RECT r = dr;
            if (clip_rect(&r, dst->w, dst->h))
                for (int y = r.top * k; y < r.bottom * k; y++)
                    for (int x = r.left * k; x < r.right * k; x++) dst->hi_z[(size_t)y * hw + x] = (WORD)(fx ? fx->dwFillDepth : 0xFFFF);
        }
    } else if (src) {
        RECT sr = { 0, 0, src->w, src->h };
        if (src_rect) sr = *src_rect;
        if (src->bpp != dst->bpp) {
            log_once("Blt between %d and %d bit surfaces not supported", src->bpp, dst->bpp);
            return DDERR_UNSUPPORTED;
        }
        if (flags & (DDBLT_KEYDEST | DDBLT_KEYDESTOVERRIDE)) log_once("Blt with destination color key not supported: ignored");
        if (flags & DDBLT_DDFX) log_once("Blt with DDFX 0x%lx not supported: plain copy", fx ? fx->dwDDFX : 0);
        BOOL key = FALSE;
        DWORD lo = 0, hi = 0;
        if ((flags & DDBLT_KEYSRCOVERRIDE) && fx) {
            key = TRUE; lo = fx->ddckSrcColorkey.dwColorSpaceLowValue; hi = fx->ddckSrcColorkey.dwColorSpaceHighValue;
        } else if ((flags & DDBLT_KEYSRC) && (src->ck_flags & DDCKEY_SRCBLT)) {
            key = TRUE; lo = src->ck_src.dwColorSpaceLowValue; hi = src->ck_src.dwColorSpaceHighValue;
        }
        if (hi < lo) hi = lo;
        copy(dst, dr, src, sr, key, lo, hi);
    } else {
        log_once("Blt flags 0x%lx without source not supported", flags);
        return DDERR_UNSUPPORTED;
    }
    dst->version++;
    if (is_front(dst)) present_frame(dst);
    return DD_OK;
}

/* ---- IDirectDrawSurface3 ---- */

static HRESULT WINAPI s_QueryInterface(void *self, REFIID iid, void **out)
{
    Surface *s = SURF(self);
    if (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_IDirectDrawSurface) ||
        IsEqualGUID(iid, &IID_IDirectDrawSurface2) || IsEqualGUID(iid, &IID_IDirectDrawSurface3)) *out = &s->dds;
    else if (IsEqualGUID(iid, &IID_IDirect3DTexture2)) *out = &s->tex2;
    else if (IsEqualGUID(iid, &IID_IDirect3DTexture)) *out = &s->tex1;
    else {
        *out = NULL;
        log_once("Surface::QueryInterface %s: not supported", fmt_guid(iid));
        return E_NOINTERFACE;
    }
    surface_addref(s);
    return S_OK;
}
static ULONG WINAPI s_AddRef(void *self) { return InterlockedIncrement(&SURF(self)->ref); }
static ULONG WINAPI s_Release(void *self)
{
    Surface *s = SURF(self);
    LONG r = s->ref - 1;
    surface_release(s);
    return r;
}

static HRESULT WINAPI s_AddAttachedSurface(void *self, void *other)
{
    Surface *s = SURF(self), *o = surface_from(other);
    if (!o || !o->zbits) {
        log_line("AddAttachedSurface of a non-z-buffer not supported");
        return DDERR_CANNOTATTACHSURFACE;
    }
    surface_addref(o);
    if (s->zbuffer) surface_release(s->zbuffer);
    s->zbuffer = o;
    return DD_OK;
}
UNIMPL1(s_AddOverlayDirtyRect)
static HRESULT WINAPI s_Blt(void *self, RECT *dr, void *src, RECT *sr, DWORD flags, DDBLTFX *fx)
{
    return do_blt(SURF(self), dr, surface_from(src), sr, flags, fx);
}
UNIMPL3(s_BltBatch)
static HRESULT WINAPI s_BltFast(void *self, DWORD x, DWORD y, void *src_iface, RECT *sr, DWORD trans)
{
    Surface *s = SURF(self), *src = surface_from(src_iface);
    if (!src) return DDERR_INVALIDPARAMS;
    RECT r = { 0, 0, src->w, src->h };
    if (sr) r = *sr;
    RECT dr = { (LONG)x, (LONG)y, (LONG)x + r.right - r.left, (LONG)y + r.bottom - r.top };
    DWORD flags = (trans & DDBLTFAST_SRCCOLORKEY) ? DDBLT_KEYSRC : 0;
    if (trans & DDBLTFAST_DESTCOLORKEY) flags |= DDBLT_KEYDEST;
    return do_blt(s, &dr, src, &r, flags, NULL);
}
static HRESULT WINAPI s_DeleteAttachedSurface(void *self, DWORD flags, void *other)
{
    Surface *s = SURF(self), *o = surface_from(other);
    if (o && s->zbuffer == o) {
        s->zbuffer = NULL;
        surface_release(o);
        return DD_OK;
    }
    return DDERR_SURFACENOTATTACHED;
}
static HRESULT WINAPI s_EnumAttachedSurfaces(void *self, void *ctx, LPDDENUMSURFACESCALLBACK cb)
{
    Surface *s = SURF(self);
    Surface *list[2] = { s->back, s->zbuffer };
    for (int i = 0; i < 2; i++) {
        if (!list[i]) continue;
        DDSURFACEDESC sd = { sizeof sd };
        fill_desc(list[i], &sd);
        surface_addref(list[i]);
        if (cb((IDirectDrawSurface *)&list[i]->dds, &sd, ctx) == DDENUMRET_CANCEL) break;
    }
    return DD_OK;
}
UNIMPL3(s_EnumOverlayZOrders)

static void pace_frames(void)
{
    static LARGE_INTEGER freq, last;
    LARGE_INTEGER now;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    LONGLONG frame = freq.QuadPart / 60;
    if (last.QuadPart && now.QuadPart - last.QuadPart < frame) {
        LONGLONG wait_ms = (frame - (now.QuadPart - last.QuadPart)) * 1000 / freq.QuadPart;
        if (wait_ms > 1) Sleep((DWORD)wait_ms - 1);
        do QueryPerformanceCounter(&now); while (now.QuadPart - last.QuadPart < frame);
    }
    last = now;
}

static HRESULT WINAPI s_Flip(void *self, void *override, DWORD flags)
{
    Surface *s = SURF(self);
    if (!s->back) return DDERR_NOTFLIPPABLE;
    raster_flush();
    Buffer t = s->buf;
    s->buf = s->back->buf;
    s->back->buf = t;
    present_frame(s);
    if (!(flags & DDFLIP_NOVSYNC)) pace_frames();
    return DD_OK;
}
static HRESULT WINAPI s_GetAttachedSurface(void *self, DDSCAPS *caps, void **out)
{
    Surface *s = SURF(self), *r = NULL;
    if ((caps->dwCaps & DDSCAPS_ZBUFFER)) r = s->zbuffer;
    else if (caps->dwCaps & (DDSCAPS_BACKBUFFER | DDSCAPS_FLIP)) r = s->back;
    if (!r) {
        *out = NULL;
        return DDERR_NOTFOUND;
    }
    surface_addref(r);
    *out = &r->dds;
    return DD_OK;
}
static HRESULT WINAPI s_GetBltStatus(void *self, DWORD f) { return DD_OK; }
static HRESULT WINAPI s_GetCaps(void *self, DDSCAPS *caps) { caps->dwCaps = SURF(self)->caps; return DD_OK; }
static HRESULT WINAPI s_GetClipper(void *self, void **out)
{
    Surface *s = SURF(self);
    if (!s->clipper) { *out = NULL; return DDERR_NOCLIPPERATTACHED; }
    InterlockedIncrement(&s->clipper->ref);
    *out = &s->clipper->iface;
    return DD_OK;
}
static HRESULT WINAPI s_GetColorKey(void *self, DWORD flags, DDCOLORKEY *ck)
{
    Surface *s = SURF(self);
    if (!(s->ck_flags & flags)) return DDERR_NOCOLORKEY;
    *ck = (flags & DDCKEY_SRCBLT) ? s->ck_src : s->ck_dst;
    return DD_OK;
}
static HRESULT WINAPI s_GetDC(void *self, HDC *dc)
{
    Surface *s = SURF(self);
    if (!s->buf.dib) return DDERR_CANTCREATEDC;
    raster_flush();
    if (s->buf.gpu_live) {
        /* The battle writes its messages over the 3D every frame (FUN_00403ed0): they go on a transparent layer
           laid over the GPU picture. Anything else gets the picture back on the CPU. */
        HDC layer = (ULONG_PTR)_ReturnAddress() == TEXT_OVERLAY_CALLER ? gpu_overlay_begin(s) : NULL;
        if (layer) {
            s->dc_count++;
            *dc = layer;
            return DD_OK;
        }
        gpu_to_cpu(s);
    }
    if (s->buf.hi_live) { /* the game writes text over its 3D: let it draw on the large picture, scaled */
        Buffer *b = &s->buf;
        if (!b->hi_dc) {
            b->hi_dc = CreateCompatibleDC(NULL);
            b->hi_old_bmp = SelectObject(b->hi_dc, b->hi_dib);
            SetGraphicsMode(b->hi_dc, GM_ADVANCED);
            XFORM x = { (FLOAT)b->hi_k, 0, 0, (FLOAT)b->hi_k, 0, 0 };
            SetWorldTransform(b->hi_dc, &x);
        }
        s->dc_count++;
        *dc = b->hi_dc;
        return DD_OK;
    }
    surface_lowres(s);
    if (!s->buf.dc) {
        s->buf.dc = CreateCompatibleDC(NULL);
        s->buf.old_bmp = SelectObject(s->buf.dc, s->buf.dib);
    }
    if (s->bpp == 8 && s->pal) {
        RGBQUAD q[256];
        for (int i = 0; i < 256; i++) {
            q[i].rgbRed = s->pal->entries[i].peRed;
            q[i].rgbGreen = s->pal->entries[i].peGreen;
            q[i].rgbBlue = s->pal->entries[i].peBlue;
            q[i].rgbReserved = 0;
        }
        SetDIBColorTable(s->buf.dc, 0, 256, q);
    }
    s->dc_count++;
    stat_2d_write(s);
    *dc = s->buf.dc;
    return DD_OK;
}
static HRESULT WINAPI s_GetFlipStatus(void *self, DWORD f) { return DD_OK; }
UNIMPL2(s_GetOverlayPosition)
static HRESULT WINAPI s_GetPalette(void *self, void **out)
{
    Surface *s = SURF(self);
    if (!s->pal) { *out = NULL; return DDERR_NOPALETTEATTACHED; }
    InterlockedIncrement(&s->pal->ref);
    *out = &s->pal->iface;
    return DD_OK;
}
static HRESULT WINAPI s_GetPixelFormat(void *self, DDPIXELFORMAT *pf) { *pf = SURF(self)->pf; return DD_OK; }
static HRESULT WINAPI s_GetSurfaceDesc(void *self, DDSURFACEDESC *sd) { fill_desc(SURF(self), sd); return DD_OK; }
static HRESULT WINAPI s_Initialize(void *self, void *dd, DDSURFACEDESC *sd) { return DDERR_ALREADYINITIALIZED; }
static HRESULT WINAPI s_IsLost(void *self) { return DD_OK; }
static HRESULT WINAPI s_Lock(void *self, RECT *r, DDSURFACEDESC *sd, DWORD flags, HANDLE ev)
{
    Surface *s = SURF(self);
    raster_flush();
    g_stat_locks++;
    stat_2d_write(s);
    surface_lowres(s);
    fill_desc(s, sd);
    sd->dwFlags |= DDSD_LPSURFACE;
    sd->lpSurface = r ? pixel_ptr(s, r->left, r->top) : pixel_ptr(s, 0, 0);
    s->version++;
    if (s->buf.dib) GdiFlush();
    return DD_OK;
}
static HRESULT WINAPI s_ReleaseDC(void *self, HDC dc)
{
    Surface *s = SURF(self);
    gpu_overlay_end(s, dc);
    GdiFlush();
    if (s->dc_count > 0) s->dc_count--;
    s->version++;
    if (is_front(s)) present_frame(s);
    return DD_OK;
}
static HRESULT WINAPI s_Restore(void *self) { return DD_OK; }
static HRESULT WINAPI s_SetClipper(void *self, void *iface)
{
    Surface *s = SURF(self);
    Clipper *c = iface ? CONTAINER(iface, Clipper, iface) : NULL;
    if (c) InterlockedIncrement(&c->ref);
    if (s->clipper) clipper_release(s->clipper);
    s->clipper = c;
    return DD_OK;
}
static HRESULT WINAPI s_SetColorKey(void *self, DWORD flags, DDCOLORKEY *ck)
{
    Surface *s = SURF(self);
    DWORD which = flags & (DDCKEY_SRCBLT | DDCKEY_DESTBLT | DDCKEY_SRCOVERLAY | DDCKEY_DESTOVERLAY);
    if (!ck) {
        s->ck_flags &= ~which;
        s->version++;
        return DD_OK;
    }
    DDCOLORKEY k = *ck;
    if (!(flags & DDCKEY_COLORSPACE)) k.dwColorSpaceHighValue = k.dwColorSpaceLowValue;
    if (which & DDCKEY_SRCBLT) s->ck_src = k;
    if (which & DDCKEY_DESTBLT) s->ck_dst = k;
    s->ck_flags |= which;
    s->version++;
    return DD_OK;
}
UNIMPL2(s_SetOverlayPosition)
static HRESULT WINAPI s_SetPalette(void *self, void *iface)
{
    Surface *s = SURF(self);
    Palette *p = palette_from(iface);
    if (p) InterlockedIncrement(&p->ref);
    if (s->pal) palette_release(s->pal);
    s->pal = p;
    s->version++;
    return DD_OK;
}
static HRESULT WINAPI s_Unlock(void *self, void *p)
{
    Surface *s = SURF(self);
    if (is_front(s)) present_frame(s);
    return DD_OK;
}
UNIMPL5(s_UpdateOverlay)
UNIMPL1(s_UpdateOverlayDisplay)
UNIMPL2(s_UpdateOverlayZOrder)
static HRESULT WINAPI s_GetDDInterface(void *self, void **out)
{
    DDraw *dd = SURF(self)->dd;
    InterlockedIncrement(&dd->ref);
    *out = &dd->dd1;
    return DD_OK;
}
static HRESULT WINAPI s_PageLock(void *self, DWORD f) { return DD_OK; }
static HRESULT WINAPI s_PageUnlock(void *self, DWORD f) { return DD_OK; }
UNIMPL2(s_SetSurfaceDesc)

static const void *const surf_vtbl[40] = {
    s_QueryInterface, s_AddRef, s_Release, s_AddAttachedSurface, s_AddOverlayDirtyRect, s_Blt, s_BltBatch,
    s_BltFast, s_DeleteAttachedSurface, s_EnumAttachedSurfaces, s_EnumOverlayZOrders, s_Flip,
    s_GetAttachedSurface, s_GetBltStatus, s_GetCaps, s_GetClipper, s_GetColorKey, s_GetDC, s_GetFlipStatus,
    s_GetOverlayPosition, s_GetPalette, s_GetPixelFormat, s_GetSurfaceDesc, s_Initialize, s_IsLost, s_Lock,
    s_ReleaseDC, s_Restore, s_SetClipper, s_SetColorKey, s_SetOverlayPosition, s_SetPalette, s_Unlock,
    s_UpdateOverlay, s_UpdateOverlayDisplay, s_UpdateOverlayZOrder, s_GetDDInterface, s_PageLock,
    s_PageUnlock, s_SetSurfaceDesc,
};

/* ---- IDirect3DTexture2 / IDirect3DTexture ---- */

static HRESULT texture_load(Surface *dst, Surface *src)
{
    if (!src) return DDERR_INVALIDPARAMS;
    raster_flush();
    if (src->w != dst->w || src->h != dst->h || src->bpp != dst->bpp) {
        log_once("Texture::Load %dx%dx%d into %dx%dx%d not supported", src->w, src->h, src->bpp, dst->w, dst->h, dst->bpp);
        return DDERR_INVALIDPARAMS;
    }
    for (int y = 0; y < src->h; y++) memcpy(pixel_ptr(dst, 0, y), pixel_ptr(src, 0, y), src->w * src->bpp / 8);
    dst->pf = src->pf;
    dst->ck_flags = src->ck_flags;
    dst->ck_src = src->ck_src;
    dst->ck_dst = src->ck_dst;
    dst->version++;
    if (src->pal) {
        InterlockedIncrement(&src->pal->ref);
        if (dst->pal) palette_release(dst->pal);
        dst->pal = src->pal;
    }
    return DD_OK;
}

static HRESULT WINAPI t2_QueryInterface(void *self, REFIID iid, void **out) { return s_QueryInterface(&TEX2(self)->dds, iid, out); }
static ULONG WINAPI t2_AddRef(void *self) { return s_AddRef(&TEX2(self)->dds); }
static ULONG WINAPI t2_Release(void *self) { return s_Release(&TEX2(self)->dds); }
static HRESULT WINAPI t2_GetHandle(void *self, void *dev, DWORD *h) { *h = texture_handle(TEX2(self)); return *h ? DD_OK : DDERR_OUTOFMEMORY; }
static HRESULT WINAPI t2_PaletteChanged(void *self, DWORD first, DWORD count) { return DD_OK; }
static HRESULT WINAPI t2_Load(void *self, void *src) { return texture_load(TEX2(self), surface_from_tex2(src)); }

static const void *const tex2_vtbl[6] = {
    t2_QueryInterface, t2_AddRef, t2_Release, t2_GetHandle, t2_PaletteChanged, t2_Load,
};

static HRESULT WINAPI t1_QueryInterface(void *self, REFIID iid, void **out) { return s_QueryInterface(&TEX1(self)->dds, iid, out); }
static ULONG WINAPI t1_AddRef(void *self) { return s_AddRef(&TEX1(self)->dds); }
static ULONG WINAPI t1_Release(void *self) { return s_Release(&TEX1(self)->dds); }
static HRESULT WINAPI t1_Initialize(void *self, void *dev, void *surf) { return DDERR_ALREADYINITIALIZED; }
static HRESULT WINAPI t1_GetHandle(void *self, void *dev, DWORD *h) { *h = texture_handle(TEX1(self)); return *h ? DD_OK : DDERR_OUTOFMEMORY; }
static HRESULT WINAPI t1_PaletteChanged(void *self, DWORD first, DWORD count) { return DD_OK; }
static HRESULT WINAPI t1_Load(void *self, void *src)
{
    Surface *s = src && ((Iface *)src)->vtbl == tex1_vtbl ? TEX1(src) : NULL;
    return texture_load(TEX1(self), s);
}
static HRESULT WINAPI t1_Unload(void *self) { return DD_OK; }

static const void *const tex1_vtbl[8] = {
    t1_QueryInterface, t1_AddRef, t1_Release, t1_Initialize, t1_GetHandle, t1_PaletteChanged, t1_Load, t1_Unload,
};
