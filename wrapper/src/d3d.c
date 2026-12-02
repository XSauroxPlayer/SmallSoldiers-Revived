/* IDirect3D2 (on the DirectDraw object), IDirect3DDevice2, IDirect3DViewport2, IDirect3DMaterial2,
   IDirect3DLight. Drawing goes to raster.c. */
#include "dd.h"
#include <stdlib.h>
#include <math.h>

#define D3D2(p) CONTAINER(p, DDraw, d3d2)
#define DEV(p) CONTAINER(p, Device, iface)
#define VP(p) CONTAINER(p, Viewport, iface)
#define MAT(p) CONTAINER(p, Material, iface)
#define LIGHT(p) CONTAINER(p, Light, iface)

static const void *const dev_vtbl[33], *const vp_vtbl[18], *const mat_vtbl[6], *const light_vtbl[6];

/* ---- device description ---- */

static void fill_primcaps(D3DPRIMCAPS *c)
{
    memset(c, 0, sizeof *c);
    c->dwSize = sizeof *c;
    c->dwMiscCaps = D3DPMISCCAPS_MASKZ | D3DPMISCCAPS_CULLNONE | D3DPMISCCAPS_CULLCW | D3DPMISCCAPS_CULLCCW;
    c->dwRasterCaps = D3DPRASTERCAPS_DITHER | D3DPRASTERCAPS_ZTEST | D3DPRASTERCAPS_SUBPIXEL | D3DPRASTERCAPS_FOGVERTEX;
    c->dwZCmpCaps = c->dwAlphaCmpCaps = 0xFF;
    c->dwSrcBlendCaps = c->dwDestBlendCaps = 0x1FFF;
    c->dwShadeCaps = D3DPSHADECAPS_COLORFLATRGB | D3DPSHADECAPS_COLORGOURAUDRGB | D3DPSHADECAPS_SPECULARFLATRGB |
                     D3DPSHADECAPS_SPECULARGOURAUDRGB | D3DPSHADECAPS_ALPHAFLATBLEND | D3DPSHADECAPS_ALPHAGOURAUDBLEND |
                     D3DPSHADECAPS_FOGFLAT | D3DPSHADECAPS_FOGGOURAUD;
    c->dwTextureCaps = D3DPTEXTURECAPS_PERSPECTIVE | D3DPTEXTURECAPS_ALPHA | D3DPTEXTURECAPS_TRANSPARENCY;
    c->dwTextureFilterCaps = D3DPTFILTERCAPS_NEAREST | D3DPTFILTERCAPS_LINEAR;
    c->dwTextureBlendCaps = D3DPTBLENDCAPS_DECAL | D3DPTBLENDCAPS_MODULATE | D3DPTBLENDCAPS_DECALALPHA |
                            D3DPTBLENDCAPS_MODULATEALPHA | D3DPTBLENDCAPS_COPY | D3DPTBLENDCAPS_ADD;
    c->dwTextureAddressCaps = D3DPTADDRESSCAPS_WRAP | D3DPTADDRESSCAPS_MIRROR | D3DPTADDRESSCAPS_CLAMP;
}

/* hardware: the HAL device's description (hw) or the software one (hel) */
static void fill_devdesc(D3DDEVICEDESC *d, BOOL present)
{
    memset(d, 0, sizeof *d);
    d->dwSize = offsetof(D3DDEVICEDESC, dwMaxTextureRepeat); /* the DirectX 5 size */
    if (!present) return;
    d->dwFlags = D3DDD_COLORMODEL | D3DDD_DEVCAPS | D3DDD_TRANSFORMCAPS | D3DDD_LIGHTINGCAPS | D3DDD_BCLIPPING |
                 D3DDD_LINECAPS | D3DDD_TRICAPS | D3DDD_DEVICERENDERBITDEPTH | D3DDD_DEVICEZBUFFERBITDEPTH |
                 D3DDD_MAXBUFFERSIZE | D3DDD_MAXVERTEXCOUNT;
    d->dcmColorModel = D3DCOLOR_RGB;
    d->dwDevCaps = D3DDEVCAPS_FLOATTLVERTEX | D3DDEVCAPS_EXECUTESYSTEMMEMORY | D3DDEVCAPS_TLVERTEXSYSTEMMEMORY |
                   D3DDEVCAPS_TEXTURESYSTEMMEMORY | D3DDEVCAPS_TEXTUREVIDEOMEMORY | D3DDEVCAPS_DRAWPRIMTLVERTEX |
                   D3DDEVCAPS_CANRENDERAFTERFLIP;
    d->dtcTransformCaps.dwSize = sizeof d->dtcTransformCaps;
    d->dtcTransformCaps.dwCaps = D3DTRANSFORMCAPS_CLIP;
    d->bClipping = TRUE;
    d->dlcLightingCaps.dwSize = sizeof d->dlcLightingCaps;
    d->dlcLightingCaps.dwCaps = D3DLIGHTCAPS_POINT | D3DLIGHTCAPS_SPOT | D3DLIGHTCAPS_DIRECTIONAL;
    d->dlcLightingCaps.dwLightingModel = D3DLIGHTINGMODEL_RGB;
    d->dlcLightingCaps.dwNumLights = MAX_LIGHTS;
    fill_primcaps(&d->dpcLineCaps);
    fill_primcaps(&d->dpcTriCaps);
    d->dwDeviceRenderBitDepth = DDBD_16;
    d->dwDeviceZBufferBitDepth = DDBD_16;
    d->dwMaxVertexCount = 65535;
    d->dwMinTextureWidth = d->dwMinTextureHeight = 1;
    d->dwMaxTextureWidth = d->dwMaxTextureHeight = 2048;
}

static void copy_desc(D3DDEVICEDESC *dst, const D3DDEVICEDESC *src)
{
    if (!dst) return;
    DWORD size = dst->dwSize && dst->dwSize < src->dwSize ? dst->dwSize : src->dwSize;
    memcpy(dst, src, size);
    dst->dwSize = size;
}

/* ---- material handles ---- */

#define MAX_MATERIALS 4096
static Material *g_materials[MAX_MATERIALS];

Material *material_from_handle(DWORD h) { return h && h < MAX_MATERIALS ? g_materials[h] : NULL; }

/* ---- IDirect3D2 ---- */

static HRESULT WINAPI d3d_QueryInterface(void *s, REFIID iid, void **out) { return ddraw_query(D3D2(s), iid, out); }
static ULONG WINAPI d3d_AddRef(void *s) { return InterlockedIncrement(&D3D2(s)->ref); }
static ULONG WINAPI d3d_Release(void *s) { return ddraw_release(D3D2(s)); }

static HRESULT WINAPI d3d_EnumDevices(void *s, LPD3DENUMDEVICESCALLBACK cb, void *ctx)
{
    D3DDEVICEDESC full, none;
    fill_devdesc(&full, TRUE);
    fill_devdesc(&none, FALSE);
    /* The game picks the primary driver's RGB device unless a 3Dfx-style secondary driver has a HAL one, and
       treats a device as hardware (blending, shadows, filtering) when its hardware description is filled.
       So both devices get the full hardware description. The game keeps the GUID pointers: they must stay valid. */
    static GUID hal, rgb;
    hal = IID_IDirect3DHALDevice;
    rgb = IID_IDirect3DRGBDevice;
    if (cb(&hal, "Small Soldiers rasterizer", "Direct3D HAL", &full, &none, ctx) == D3DENUMRET_CANCEL) return D3D_OK;
    cb(&rgb, "Small Soldiers rasterizer", "RGB Emulation", &full, &none, ctx);
    return D3D_OK;
}

static HRESULT WINAPI d3d_CreateLight(void *s, void **out, IUnknown *outer)
{
    Light *l = calloc(1, sizeof *l);
    l->iface.vtbl = light_vtbl;
    l->ref = 1;
    *out = &l->iface;
    return D3D_OK;
}

static HRESULT WINAPI d3d_CreateMaterial(void *s, void **out, IUnknown *outer)
{
    Material *m = calloc(1, sizeof *m);
    m->iface.vtbl = mat_vtbl;
    m->ref = 1;
    m->m.dwSize = sizeof m->m;
    *out = &m->iface;
    return D3D_OK;
}

static HRESULT WINAPI d3d_CreateViewport(void *s, void **out, IUnknown *outer)
{
    Viewport *v = calloc(1, sizeof *v);
    v->iface.vtbl = vp_vtbl;
    v->ref = 1;
    *out = &v->iface;
    return D3D_OK;
}

static HRESULT WINAPI d3d_FindDevice(void *s, D3DFINDDEVICESEARCH *search, D3DFINDDEVICERESULT *res)
{
    D3DFINDDEVICERESULT r;
    memset(&r, 0, sizeof r);
    r.dwSize = res->dwSize;
    r.guid = IID_IDirect3DHALDevice;
    fill_devdesc(&r.ddHwDesc, TRUE);
    fill_devdesc(&r.ddSwDesc, FALSE);
    memcpy(res, &r, min(res->dwSize, sizeof r));
    return D3D_OK;
}

static HRESULT WINAPI d3d_CreateDevice(void *s, REFCLSID guid, void *surface, void **out)
{
    Surface *target = surface_from(surface);
    log_debug("CreateDevice %s on surface %p", fmt_guid(guid), target);
    if (!target) return DDERR_INVALIDPARAMS;
    Device *d = calloc(1, sizeof *d);
    d->iface.vtbl = dev_vtbl;
    d->ref = 1;
    d->dd = D3D2(s);
    InterlockedIncrement(&d->dd->ref);
    d->target = target;
    surface_addref(target);
    DWORD *rs = d->rs;
    rs[D3DRENDERSTATE_TEXTUREADDRESS] = rs[D3DRENDERSTATE_TEXTUREADDRESSU] = rs[D3DRENDERSTATE_TEXTUREADDRESSV] = D3DTADDRESS_WRAP;
    rs[D3DRENDERSTATE_TEXTUREPERSPECTIVE] = TRUE;
    rs[D3DRENDERSTATE_ZENABLE] = target->zbuffer != NULL;
    rs[D3DRENDERSTATE_FILLMODE] = D3DFILL_SOLID;
    rs[D3DRENDERSTATE_SHADEMODE] = D3DSHADE_GOURAUD;
    rs[D3DRENDERSTATE_ZWRITEENABLE] = TRUE;
    rs[D3DRENDERSTATE_LASTPIXEL] = TRUE;
    rs[D3DRENDERSTATE_TEXTUREMAG] = rs[D3DRENDERSTATE_TEXTUREMIN] = D3DFILTER_NEAREST;
    rs[D3DRENDERSTATE_SRCBLEND] = D3DBLEND_ONE;
    rs[D3DRENDERSTATE_DESTBLEND] = D3DBLEND_ZERO;
    rs[D3DRENDERSTATE_TEXTUREMAPBLEND] = D3DTBLEND_MODULATE;
    rs[D3DRENDERSTATE_CULLMODE] = D3DCULL_CCW;
    rs[D3DRENDERSTATE_ZFUNC] = D3DCMP_LESSEQUAL;
    rs[D3DRENDERSTATE_ALPHAFUNC] = D3DCMP_ALWAYS;
    rs[D3DRENDERSTATE_SPECULARENABLE] = TRUE;
    d->ls[D3DLIGHTSTATE_COLORMODEL] = D3DCOLOR_RGB;
    D3DMATRIX id = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    d->world = d->view = d->proj = id;
    *out = &d->iface;
    return D3D_OK;
}

const void *const d3d2_vtbl[] = {
    d3d_QueryInterface, d3d_AddRef, d3d_Release, d3d_EnumDevices, d3d_CreateLight, d3d_CreateMaterial,
    d3d_CreateViewport, d3d_FindDevice, d3d_CreateDevice,
};

/* ---- IDirect3DDevice2 ---- */

static HRESULT WINAPI dev_QueryInterface(void *s, REFIID iid, void **out)
{
    if (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_IDirect3DDevice2)) {
        InterlockedIncrement(&DEV(s)->ref);
        *out = s;
        return S_OK;
    }
    log_once("Device::QueryInterface %s: not supported", fmt_guid(iid));
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI dev_AddRef(void *s) { return InterlockedIncrement(&DEV(s)->ref); }
static ULONG WINAPI dev_Release(void *s)
{
    Device *d = DEV(s);
    LONG r = InterlockedDecrement(&d->ref);
    if (!r) {
        for (int i = 0; i < d->nviewports; i++) ((IUnknownVtbl *)d->viewports[i]->iface.vtbl)->Release((IUnknown *)&d->viewports[i]->iface);
        surface_release(d->target);
        ddraw_release(d->dd);
        free(d->imm_verts);
        free(d);
    }
    return r;
}
static HRESULT WINAPI dev_GetCaps(void *s, D3DDEVICEDESC *hw, D3DDEVICEDESC *hel)
{
    D3DDEVICEDESC full, none;
    fill_devdesc(&full, TRUE);
    fill_devdesc(&none, FALSE);
    copy_desc(hw, &full);
    copy_desc(hel, &none);
    return D3D_OK;
}
static HRESULT WINAPI dev_SwapTextureHandles(void *s, void *a, void *b)
{
    Surface *x = surface_from_tex2(a), *y = surface_from_tex2(b);
    if (!x || !y) return DDERR_INVALIDPARAMS;
    DWORD hx = x->tex_handle, hy = y->tex_handle;
    texture_set_handle(x, hy);
    texture_set_handle(y, hx);
    return D3D_OK;
}
static HRESULT WINAPI dev_GetStats(void *s, D3DSTATS *st) { DWORD n = st->dwSize; memset(st, 0, n); st->dwSize = n; return D3D_OK; }
static HRESULT WINAPI dev_AddViewport(void *s, void *vp_iface)
{
    Device *d = DEV(s);
    Viewport *v = VP(vp_iface);
    if (d->nviewports == MAX_VIEWPORTS) return DDERR_OUTOFMEMORY;
    InterlockedIncrement(&v->ref);
    v->dev = d;
    d->viewports[d->nviewports++] = v;
    return D3D_OK;
}
static HRESULT WINAPI dev_DeleteViewport(void *s, void *vp_iface)
{
    Device *d = DEV(s);
    for (int i = 0; i < d->nviewports; i++)
        if (&d->viewports[i]->iface == vp_iface) {
            Viewport *v = d->viewports[i];
            memmove(d->viewports + i, d->viewports + i + 1, (d->nviewports - i - 1) * sizeof *d->viewports);
            d->nviewports--;
            if (d->current == v) d->current = NULL;
            v->dev = NULL;
            ((IUnknownVtbl *)v->iface.vtbl)->Release((IUnknown *)&v->iface);
            return D3D_OK;
        }
    return DDERR_INVALIDPARAMS;
}
UNIMPL3(dev_NextViewport)
static HRESULT WINAPI dev_EnumTextureFormats(void *s, LPD3DENUMTEXTUREFORMATSCALLBACK cb, void *ctx)
{
    /* The game takes the first format that fits, so 4444 comes before 1555: the soft character shadows need more
       than one bit of alpha, or they vanish. It rejects 32-bit formats. */
    static const struct { DWORD flags, bits, r, g, b, a; } fmts[] = {
        { DDPF_RGB, 16, 0xF800, 0x07E0, 0x001F, 0 },
        { DDPF_RGB | DDPF_ALPHAPIXELS, 16, 0x0F00, 0x00F0, 0x000F, 0xF000 },
        { DDPF_RGB | DDPF_ALPHAPIXELS, 16, 0x7C00, 0x03E0, 0x001F, 0x8000 },
        { DDPF_RGB | DDPF_PALETTEINDEXED8, 8, 0, 0, 0, 0 },
    };
    for (int i = 0; i < ARRAYSIZE(fmts); i++) {
        DDSURFACEDESC sd;
        memset(&sd, 0, sizeof sd);
        sd.dwSize = sizeof sd;
        sd.dwFlags = DDSD_CAPS | DDSD_PIXELFORMAT;
        sd.ddsCaps.dwCaps = DDSCAPS_TEXTURE;
        sd.ddpfPixelFormat.dwSize = sizeof sd.ddpfPixelFormat;
        sd.ddpfPixelFormat.dwFlags = fmts[i].flags;
        sd.ddpfPixelFormat.dwRGBBitCount = fmts[i].bits;
        sd.ddpfPixelFormat.dwRBitMask = fmts[i].r;
        sd.ddpfPixelFormat.dwGBitMask = fmts[i].g;
        sd.ddpfPixelFormat.dwBBitMask = fmts[i].b;
        sd.ddpfPixelFormat.dwRGBAlphaBitMask = fmts[i].a;
        HRESULT r = cb(&sd, ctx);
        if (r == D3DENUMRET_CANCEL) break;
    }
    return D3D_OK;
}
static HRESULT WINAPI dev_BeginScene(void *s) { return D3D_OK; }
static HRESULT WINAPI dev_EndScene(void *s) { return D3D_OK; }
static HRESULT WINAPI dev_GetDirect3D(void *s, void **out)
{
    DDraw *dd = DEV(s)->dd;
    InterlockedIncrement(&dd->ref);
    *out = &dd->d3d2;
    return D3D_OK;
}
static HRESULT WINAPI dev_SetCurrentViewport(void *s, void *vp_iface)
{
    DEV(s)->current = vp_iface ? VP(vp_iface) : NULL;
    return D3D_OK;
}
static HRESULT WINAPI dev_GetCurrentViewport(void *s, void **out)
{
    Device *d = DEV(s);
    if (!d->current) { *out = NULL; return D3DERR_NOCURRENTVIEWPORT; }
    InterlockedIncrement(&d->current->ref);
    *out = &d->current->iface;
    return D3D_OK;
}
static HRESULT WINAPI dev_SetRenderTarget(void *s, void *surface, DWORD flags)
{
    Device *d = DEV(s);
    Surface *t = surface_from(surface);
    if (!t) return DDERR_INVALIDPARAMS;
    surface_addref(t);
    surface_release(d->target);
    d->target = t;
    return D3D_OK;
}
static HRESULT WINAPI dev_GetRenderTarget(void *s, void **out)
{
    Device *d = DEV(s);
    surface_addref(d->target);
    *out = &d->target->dds;
    return D3D_OK;
}

static int vertex_size(D3DVERTEXTYPE vt) { return vt == D3DVT_TLVERTEX ? sizeof(D3DTLVERTEX) : vt == D3DVT_LVERTEX ? sizeof(D3DLVERTEX) : sizeof(D3DVERTEX); }

static HRESULT WINAPI dev_Begin(void *s, D3DPRIMITIVETYPE prim, D3DVERTEXTYPE vt, DWORD flags)
{
    Device *d = DEV(s);
    d->imm_prim = prim;
    d->imm_vt = vt;
    d->imm_count = 0;
    return D3D_OK;
}
UNIMPL5(dev_BeginIndexed)
static HRESULT WINAPI dev_Vertex(void *s, void *v)
{
    Device *d = DEV(s);
    int size = vertex_size(d->imm_vt);
    if (d->imm_count == d->imm_cap) {
        d->imm_cap = d->imm_cap ? d->imm_cap * 2 : 64;
        d->imm_verts = realloc(d->imm_verts, d->imm_cap * size);
    }
    memcpy(d->imm_verts + d->imm_count++ * size, v, size);
    return D3D_OK;
}
UNIMPL1(dev_Index)
static HRESULT WINAPI dev_End(void *s, DWORD flags)
{
    Device *d = DEV(s);
    raster_draw(d, d->imm_prim, d->imm_vt, d->imm_verts, d->imm_count, NULL, 0, flags);
    d->imm_count = 0;
    return D3D_OK;
}
static HRESULT WINAPI dev_GetRenderState(void *s, D3DRENDERSTATETYPE st, DWORD *v)
{
    if ((DWORD)st >= 256) return DDERR_INVALIDPARAMS;
    *v = DEV(s)->rs[st];
    return D3D_OK;
}
static HRESULT WINAPI dev_SetRenderState(void *s, D3DRENDERSTATETYPE st, DWORD v)
{
    Device *d = DEV(s);
    if ((DWORD)st >= 256) return DDERR_INVALIDPARAMS;
    d->rs[st] = v;
    if (st == D3DRENDERSTATE_TEXTUREADDRESS) d->rs[D3DRENDERSTATE_TEXTUREADDRESSU] = d->rs[D3DRENDERSTATE_TEXTUREADDRESSV] = v;
    return D3D_OK;
}
static HRESULT WINAPI dev_GetLightState(void *s, D3DLIGHTSTATETYPE st, DWORD *v)
{
    if ((DWORD)st >= 16) return DDERR_INVALIDPARAMS;
    *v = DEV(s)->ls[st];
    return D3D_OK;
}
static HRESULT WINAPI dev_SetLightState(void *s, D3DLIGHTSTATETYPE st, DWORD v)
{
    if ((DWORD)st >= 16) return DDERR_INVALIDPARAMS;
    DEV(s)->ls[st] = v;
    return D3D_OK;
}
static D3DMATRIX *matrix_of(Device *d, D3DTRANSFORMSTATETYPE t)
{
    return t == D3DTRANSFORMSTATE_WORLD ? &d->world : t == D3DTRANSFORMSTATE_VIEW ? &d->view :
           t == D3DTRANSFORMSTATE_PROJECTION ? &d->proj : NULL;
}
static HRESULT WINAPI dev_SetTransform(void *s, D3DTRANSFORMSTATETYPE t, D3DMATRIX *m)
{
    D3DMATRIX *dst = matrix_of(DEV(s), t);
    if (!dst || !m) return DDERR_INVALIDPARAMS;
    *dst = *m;
    return D3D_OK;
}
static HRESULT WINAPI dev_GetTransform(void *s, D3DTRANSFORMSTATETYPE t, D3DMATRIX *m)
{
    D3DMATRIX *src = matrix_of(DEV(s), t);
    if (!src || !m) return DDERR_INVALIDPARAMS;
    *m = *src;
    return D3D_OK;
}
void matrix_multiply(D3DMATRIX *out, const D3DMATRIX *a, const D3DMATRIX *b)
{
    const float *x = &a->_11, *y = &b->_11;
    float r[16];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            r[i * 4 + j] = x[i * 4] * y[j] + x[i * 4 + 1] * y[4 + j] + x[i * 4 + 2] * y[8 + j] + x[i * 4 + 3] * y[12 + j];
    memcpy(&out->_11, r, sizeof r);
}
static HRESULT WINAPI dev_MultiplyTransform(void *s, D3DTRANSFORMSTATETYPE t, D3DMATRIX *m)
{
    D3DMATRIX *dst = matrix_of(DEV(s), t);
    if (!dst || !m) return DDERR_INVALIDPARAMS;
    matrix_multiply(dst, m, dst);
    return D3D_OK;
}
static HRESULT WINAPI dev_DrawPrimitive(void *s, D3DPRIMITIVETYPE prim, D3DVERTEXTYPE vt, void *verts, DWORD n, DWORD flags)
{
    raster_draw(DEV(s), prim, vt, verts, n, NULL, 0, flags);
    return D3D_OK;
}
static HRESULT WINAPI dev_DrawIndexedPrimitive(void *s, D3DPRIMITIVETYPE prim, D3DVERTEXTYPE vt, void *verts, DWORD n,
                                               WORD *idx, DWORD nidx, DWORD flags)
{
    raster_draw(DEV(s), prim, vt, verts, n, idx, nidx, flags);
    return D3D_OK;
}
static HRESULT WINAPI dev_SetClipStatus(void *s, D3DCLIPSTATUS *c) { return D3D_OK; }
static HRESULT WINAPI dev_GetClipStatus(void *s, D3DCLIPSTATUS *c) { memset(c, 0, sizeof *c); return D3D_OK; }

static const void *const dev_vtbl[33] = {
    dev_QueryInterface, dev_AddRef, dev_Release, dev_GetCaps, dev_SwapTextureHandles, dev_GetStats,
    dev_AddViewport, dev_DeleteViewport, dev_NextViewport, dev_EnumTextureFormats, dev_BeginScene, dev_EndScene,
    dev_GetDirect3D, dev_SetCurrentViewport, dev_GetCurrentViewport, dev_SetRenderTarget, dev_GetRenderTarget,
    dev_Begin, dev_BeginIndexed, dev_Vertex, dev_Index, dev_End, dev_GetRenderState, dev_SetRenderState,
    dev_GetLightState, dev_SetLightState, dev_SetTransform, dev_GetTransform, dev_MultiplyTransform,
    dev_DrawPrimitive, dev_DrawIndexedPrimitive, dev_SetClipStatus, dev_GetClipStatus,
};

/* ---- IDirect3DViewport2 ---- */

static HRESULT WINAPI vp_QueryInterface(void *s, REFIID iid, void **out)
{
    if (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_IDirect3DViewport) || IsEqualGUID(iid, &IID_IDirect3DViewport2)) {
        InterlockedIncrement(&VP(s)->ref);
        *out = s;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI vp_AddRef(void *s) { return InterlockedIncrement(&VP(s)->ref); }
static ULONG WINAPI vp_Release(void *s)
{
    Viewport *v = VP(s);
    LONG r = InterlockedDecrement(&v->ref);
    if (!r) {
        for (int i = 0; i < v->nlights; i++) ((IUnknownVtbl *)v->lights[i]->iface.vtbl)->Release((IUnknown *)&v->lights[i]->iface);
        free(v);
    }
    return r;
}
static HRESULT WINAPI vp_Initialize(void *s, void *d3d) { return DDERR_ALREADYINITIALIZED; }
static HRESULT WINAPI vp_GetViewport(void *s, D3DVIEWPORT *v) { DWORD n = v->dwSize; *v = VP(s)->v1; if (n) v->dwSize = n; return D3D_OK; }
static HRESULT WINAPI vp_SetViewport(void *s, D3DVIEWPORT *v)
{
    Viewport *vp = VP(s);
    vp->v1 = *v;
    vp->is_v2 = FALSE;
    vp->v2.dwX = v->dwX; vp->v2.dwY = v->dwY; vp->v2.dwWidth = v->dwWidth; vp->v2.dwHeight = v->dwHeight;
    vp->v2.dvMinZ = v->dvMinZ; vp->v2.dvMaxZ = v->dvMaxZ;
    return D3D_OK;
}
static HRESULT WINAPI vp_TransformVertices(void *s, DWORD n, D3DTRANSFORMDATA *td, DWORD flags, DWORD *offscreen)
{
    return raster_transform_vertices(VP(s), n, td, flags, offscreen);
}
UNIMPL2(vp_LightElements)
static HRESULT WINAPI vp_SetBackground(void *s, DWORD h) { VP(s)->background = h; return D3D_OK; }
static HRESULT WINAPI vp_GetBackground(void *s, DWORD *h, BOOL *valid) { *h = VP(s)->background; *valid = VP(s)->background != 0; return D3D_OK; }
UNIMPL1(vp_SetBackgroundDepth)
UNIMPL2(vp_GetBackgroundDepth)
static HRESULT WINAPI vp_Clear(void *s, DWORD count, D3DRECT *rects, DWORD flags)
{
    Viewport *v = VP(s);
    if (!v->dev) return D3DERR_VIEWPORTHASNODEVICE;
    Viewport *saved = v->dev->current;
    v->dev->current = v;
    raster_clear(v->dev, count, rects, flags);
    v->dev->current = saved;
    return D3D_OK;
}
static HRESULT WINAPI vp_AddLight(void *s, void *light)
{
    Viewport *v = VP(s);
    if (v->nlights == MAX_LIGHTS) return DDERR_OUTOFMEMORY;
    Light *l = LIGHT(light);
    InterlockedIncrement(&l->ref);
    l->vp = v;
    v->lights[v->nlights++] = l;
    return D3D_OK;
}
static HRESULT WINAPI vp_DeleteLight(void *s, void *light)
{
    Viewport *v = VP(s);
    for (int i = 0; i < v->nlights; i++)
        if (&v->lights[i]->iface == light) {
            Light *l = v->lights[i];
            memmove(v->lights + i, v->lights + i + 1, (v->nlights - i - 1) * sizeof *v->lights);
            v->nlights--;
            l->vp = NULL;
            ((IUnknownVtbl *)l->iface.vtbl)->Release((IUnknown *)&l->iface);
            return D3D_OK;
        }
    return DDERR_INVALIDPARAMS;
}
UNIMPL3(vp_NextLight)
static HRESULT WINAPI vp_GetViewport2(void *s, D3DVIEWPORT2 *v) { DWORD n = v->dwSize; *v = VP(s)->v2; if (n) v->dwSize = n; return D3D_OK; }
static HRESULT WINAPI vp_SetViewport2(void *s, D3DVIEWPORT2 *v)
{
    Viewport *vp = VP(s);
    if (memcmp(&vp->v2.dwX, &v->dwX, 4 * sizeof(DWORD)))
        log_debug("viewport %lu,%lu %lux%lu", v->dwX, v->dwY, v->dwWidth, v->dwHeight);
    vp->v2 = *v;
    vp->is_v2 = TRUE;
    return D3D_OK;
}

static const void *const vp_vtbl[18] = {
    vp_QueryInterface, vp_AddRef, vp_Release, vp_Initialize, vp_GetViewport, vp_SetViewport,
    vp_TransformVertices, vp_LightElements, vp_SetBackground, vp_GetBackground, vp_SetBackgroundDepth,
    vp_GetBackgroundDepth, vp_Clear, vp_AddLight, vp_DeleteLight, vp_NextLight, vp_GetViewport2, vp_SetViewport2,
};

/* ---- IDirect3DMaterial2 ---- */

static HRESULT WINAPI mat_QueryInterface(void *s, REFIID iid, void **out)
{
    if (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_IDirect3DMaterial2)) {
        InterlockedIncrement(&MAT(s)->ref);
        *out = s;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI mat_AddRef(void *s) { return InterlockedIncrement(&MAT(s)->ref); }
static ULONG WINAPI mat_Release(void *s)
{
    Material *m = MAT(s);
    LONG r = InterlockedDecrement(&m->ref);
    if (!r) {
        if (m->handle) g_materials[m->handle] = NULL;
        free(m);
    }
    return r;
}
static HRESULT WINAPI mat_SetMaterial(void *s, D3DMATERIAL *m) { MAT(s)->m = *m; return D3D_OK; }
static HRESULT WINAPI mat_GetMaterial(void *s, D3DMATERIAL *m) { *m = MAT(s)->m; return D3D_OK; }
static HRESULT WINAPI mat_GetHandle(void *s, void *dev, DWORD *h)
{
    Material *m = MAT(s);
    if (!m->handle)
        for (DWORD i = 1; i < MAX_MATERIALS; i++)
            if (!g_materials[i]) {
                g_materials[i] = m;
                m->handle = i;
                break;
            }
    *h = m->handle;
    return m->handle ? D3D_OK : DDERR_OUTOFMEMORY;
}

static const void *const mat_vtbl[6] = {
    mat_QueryInterface, mat_AddRef, mat_Release, mat_SetMaterial, mat_GetMaterial, mat_GetHandle,
};

/* ---- IDirect3DLight ---- */

static HRESULT WINAPI light_QueryInterface(void *s, REFIID iid, void **out)
{
    if (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_IDirect3DLight)) {
        InterlockedIncrement(&LIGHT(s)->ref);
        *out = s;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI light_AddRef(void *s) { return InterlockedIncrement(&LIGHT(s)->ref); }
static ULONG WINAPI light_Release(void *s)
{
    LONG r = InterlockedDecrement(&LIGHT(s)->ref);
    if (!r) free(LIGHT(s));
    return r;
}
static HRESULT WINAPI light_Initialize(void *s, void *d3d) { return DDERR_ALREADYINITIALIZED; }
static HRESULT WINAPI light_SetLight(void *s, D3DLIGHT *l)
{
    Light *x = LIGHT(s);
    memset(&x->l, 0, sizeof x->l);
    memcpy(&x->l, l, min(l->dwSize, sizeof x->l));
    if (l->dwSize < sizeof(D3DLIGHT2)) x->l.dwFlags = D3DLIGHT_ACTIVE; /* D3DLIGHT: always on */
    return D3D_OK;
}
static HRESULT WINAPI light_GetLight(void *s, D3DLIGHT *l)
{
    DWORD n = l->dwSize ? l->dwSize : sizeof(D3DLIGHT);
    memcpy(l, &LIGHT(s)->l, min(n, sizeof(D3DLIGHT2)));
    l->dwSize = n;
    return D3D_OK;
}

static const void *const light_vtbl[6] = {
    light_QueryInterface, light_AddRef, light_Release, light_Initialize, light_SetLight, light_GetLight,
};
