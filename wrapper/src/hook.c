/* Vtable hooks on the real DirectDraw / Direct3D objects: every method is routed through a 10-byte thunk
   (push slot; jmp generic_entry) that records the call on a per-thread shadow stack, calls the original
   and logs one line with arguments and result when it returns. */
#define CINTERFACE
#include <windows.h>
#include <ddraw.h>
#include <d3d.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hook.h"
#include "log.h"

#define UNK "QueryInterface", "AddRef", "Release"
#define DD_M UNK, "Compact", "CreateClipper", "CreatePalette", "CreateSurface", "DuplicateSurface", \
    "EnumDisplayModes", "EnumSurfaces", "FlipToGDISurface", "GetCaps", "GetDisplayMode", "GetFourCCCodes", \
    "GetGDISurface", "GetMonitorFrequency", "GetScanLine", "GetVerticalBlankStatus", "Initialize", \
    "RestoreDisplayMode", "SetCooperativeLevel", "SetDisplayMode", "WaitForVerticalBlank"
#define DD4_M DD_M, "GetAvailableVidMem", "GetSurfaceFromDC", "RestoreAllSurfaces", "TestCooperativeLevel", \
    "GetDeviceIdentifier"
#define SURF_M UNK, "AddAttachedSurface", "AddOverlayDirtyRect", "Blt", "BltBatch", "BltFast", \
    "DeleteAttachedSurface", "EnumAttachedSurfaces", "EnumOverlayZOrders", "Flip", "GetAttachedSurface", \
    "GetBltStatus", "GetCaps", "GetClipper", "GetColorKey", "GetDC", "GetFlipStatus", "GetOverlayPosition", \
    "GetPalette", "GetPixelFormat", "GetSurfaceDesc", "Initialize", "IsLost", "Lock", "ReleaseDC", "Restore", \
    "SetClipper", "SetColorKey", "SetOverlayPosition", "SetPalette", "Unlock", "UpdateOverlay", \
    "UpdateOverlayDisplay", "UpdateOverlayZOrder"
#define SURF3_M SURF_M, "GetDDInterface", "PageLock", "PageUnlock", "SetSurfaceDesc"
#define SURF4_M SURF3_M, "SetPrivateData", "GetPrivateData", "FreePrivateData", "GetUniquenessValue", \
    "ChangeUniquenessValue"

static const char *const m_dd1[] = { DD_M };
static const char *const m_dd2[] = { DD_M, "GetAvailableVidMem" };
static const char *const m_dd4[] = { DD4_M };
static const char *const m_dd7[] = { DD4_M, "StartModeTest", "EvaluateMode" };
static const char *const m_surf1[] = { SURF_M };
static const char *const m_surf2[] = { SURF_M, "GetDDInterface", "PageLock", "PageUnlock" };
static const char *const m_surf3[] = { SURF3_M };
static const char *const m_surf4[] = { SURF4_M };
static const char *const m_surf7[] = { SURF4_M, "SetPriority", "GetPriority", "SetLOD", "GetLOD" };
static const char *const m_pal[] = { UNK, "GetCaps", "GetEntries", "Initialize", "SetEntries" };
static const char *const m_clip[] = { UNK, "GetClipList", "GetHWnd", "Initialize", "IsClipListChanged",
    "SetClipList", "SetHWnd" };
static const char *const m_d3d1[] = { UNK, "Initialize", "EnumDevices", "CreateLight", "CreateMaterial",
    "CreateViewport", "FindDevice" };
static const char *const m_d3d2[] = { UNK, "EnumDevices", "CreateLight", "CreateMaterial", "CreateViewport",
    "FindDevice", "CreateDevice" };
static const char *const m_dev2[] = { UNK, "GetCaps", "SwapTextureHandles", "GetStats", "AddViewport",
    "DeleteViewport", "NextViewport", "EnumTextureFormats", "BeginScene", "EndScene", "GetDirect3D",
    "SetCurrentViewport", "GetCurrentViewport", "SetRenderTarget", "GetRenderTarget", "Begin", "BeginIndexed",
    "Vertex", "Index", "End", "GetRenderState", "SetRenderState", "GetLightState", "SetLightState",
    "SetTransform", "GetTransform", "MultiplyTransform", "DrawPrimitive", "DrawIndexedPrimitive",
    "SetClipStatus", "GetClipStatus" };
static const char *const m_vp2[] = { UNK, "Initialize", "GetViewport", "SetViewport", "TransformVertices",
    "LightElements", "SetBackground", "GetBackground", "SetBackgroundDepth", "GetBackgroundDepth", "Clear",
    "AddLight", "DeleteLight", "NextLight", "GetViewport2", "SetViewport2" };
static const char *const m_tex1[] = { UNK, "Initialize", "GetHandle", "PaletteChanged", "Load", "Unload" };
static const char *const m_tex2[] = { UNK, "GetHandle", "PaletteChanged", "Load" };
static const char *const m_mat2[] = { UNK, "SetMaterial", "GetMaterial", "GetHandle" };
static const char *const m_light[] = { UNK, "Initialize", "SetLight", "GetLight" };

typedef struct { const char *name; const char *const *methods; int count; } KindInfo;
#define KI(n, m) { n, m, ARRAYSIZE(m) }
static const KindInfo kinds[K_COUNT] = {
    KI("DDraw", m_dd1), KI("DDraw2", m_dd2), KI("DDraw4", m_dd4), KI("DDraw7", m_dd7),
    KI("Surf", m_surf1), KI("Surf2", m_surf2), KI("Surf3", m_surf3), KI("Surf4", m_surf4), KI("Surf7", m_surf7),
    KI("Palette", m_pal), KI("Clipper", m_clip),
    KI("D3D", m_d3d1), KI("D3D2", m_d3d2), KI("Device2", m_dev2), KI("Viewport2", m_vp2),
    KI("Texture", m_tex1), KI("Texture2", m_tex2), KI("Material2", m_mat2), KI("Light", m_light),
};

/* What to do with a call besides logging it: wrap enumeration callbacks, hook returned objects. */
enum Op {
    OP_NONE, OP_QI, OP_CREATESURFACE, OP_CREATEPALETTE, OP_CREATECLIPPER, OP_GETGDISURFACE, OP_GETATTACHED,
    OP_GETCLIPPER, OP_GETPALETTE, OP_CREATELIGHT, OP_CREATEMATERIAL, OP_CREATEVIEWPORT, OP_CREATEDEVICE,
    OP_GETD3D, OP_GETVIEWPORT, OP_GETRENDERTARGET, OP_ENUMDEVICES, OP_ENUMTEXFORMATS, OP_ENUMMODES,
};

typedef struct {
    int kind, slot, op;
    const char *name;
    void *orig;
    volatile LONG count;
} Slot;

typedef struct Call {
    Slot *slot;
    ULONG_PTR ret;
    void *self;
    ULONG_PTR a[10];       /* copy of the arguments after `this`, taken before the call */
    void *user_cb, *user_ctx; /* the game's enumeration callback while we enumerate in its place */
} Call;

#define MAX_SLOTS 4096
#define MAX_DEPTH 256
static Slot g_slots[MAX_SLOTS];
static LONG g_nslots;
static BYTE *g_thunks;
static SIZE_T g_thunk_used;
static void **g_vtables[256];
static int g_nvtables;
static SRWLOCK g_lock = SRWLOCK_INIT;
static LONG g_limit = -1;

static __declspec(thread) Call t_calls[MAX_DEPTH];
static __declspec(thread) int t_depth;

static int op_for(int kind, const char *m)
{
    int dd = kind <= K_DD7, surf = kind >= K_SURF1 && kind <= K_SURF7;
    if (!strcmp(m, "QueryInterface")) return OP_QI;
    if (dd && !strcmp(m, "CreateSurface")) return OP_CREATESURFACE;
    if (dd && !strcmp(m, "CreatePalette")) return OP_CREATEPALETTE;
    if (dd && !strcmp(m, "CreateClipper")) return OP_CREATECLIPPER;
    if (dd && !strcmp(m, "GetGDISurface")) return OP_GETGDISURFACE;
    if (dd && !strcmp(m, "EnumDisplayModes")) return OP_ENUMMODES;
    if (surf && !strcmp(m, "GetAttachedSurface")) return OP_GETATTACHED;
    if (surf && !strcmp(m, "GetClipper")) return OP_GETCLIPPER;
    if (surf && !strcmp(m, "GetPalette")) return OP_GETPALETTE;
    if (kind == K_D3D1 || kind == K_D3D2) {
        if (!strcmp(m, "CreateLight")) return OP_CREATELIGHT;
        if (!strcmp(m, "CreateMaterial")) return OP_CREATEMATERIAL;
        if (!strcmp(m, "CreateViewport")) return OP_CREATEVIEWPORT;
        if (!strcmp(m, "CreateDevice")) return OP_CREATEDEVICE;
        if (!strcmp(m, "EnumDevices")) return OP_ENUMDEVICES;
    }
    if (kind == K_DEV2) {
        if (!strcmp(m, "GetDirect3D")) return OP_GETD3D;
        if (!strcmp(m, "GetCurrentViewport")) return OP_GETVIEWPORT;
        if (!strcmp(m, "GetRenderTarget")) return OP_GETRENDERTARGET;
        if (!strcmp(m, "EnumTextureFormats")) return OP_ENUMTEXFORMATS;
    }
    return OP_NONE;
}

/* ---- formatting helpers ---- */

typedef struct { DWORD bit; const char *name; } Flag;
#define F(x) { x, #x }

static const char *fmt_flags(DWORD v, const Flag *t, int n)
{
    char b[400];
    int len = snprintf(b, sizeof b, "0x%lx", v);
    for (int i = 0; i < n && len < (int)sizeof b - 40; i++)
        if (t[i].bit && (v & t[i].bit) == t[i].bit) len += snprintf(b + len, sizeof b - len, "%s%s", len ? "|" : "", t[i].name);
    return fmt("%s", b);
}

static const Flag f_scl[] = { F(DDSCL_FULLSCREEN), F(DDSCL_ALLOWREBOOT), F(DDSCL_NOWINDOWCHANGES), F(DDSCL_NORMAL),
    F(DDSCL_EXCLUSIVE), F(DDSCL_ALLOWMODEX), F(DDSCL_SETFOCUSWINDOW), F(DDSCL_SETDEVICEWINDOW),
    F(DDSCL_CREATEDEVICEWINDOW), F(DDSCL_MULTITHREADED), F(DDSCL_FPUSETUP), F(DDSCL_FPUPRESERVE) };
static const Flag f_caps[] = { F(DDSCAPS_ALPHA), F(DDSCAPS_BACKBUFFER), F(DDSCAPS_COMPLEX), F(DDSCAPS_FLIP),
    F(DDSCAPS_FRONTBUFFER), F(DDSCAPS_OFFSCREENPLAIN), F(DDSCAPS_OVERLAY), F(DDSCAPS_PALETTE),
    F(DDSCAPS_PRIMARYSURFACE), F(DDSCAPS_SYSTEMMEMORY), F(DDSCAPS_TEXTURE), F(DDSCAPS_3DDEVICE),
    F(DDSCAPS_VIDEOMEMORY), F(DDSCAPS_VISIBLE), F(DDSCAPS_WRITEONLY), F(DDSCAPS_ZBUFFER), F(DDSCAPS_OWNDC),
    F(DDSCAPS_MIPMAP), F(DDSCAPS_ALLOCONLOAD), F(DDSCAPS_LOCALVIDMEM), F(DDSCAPS_NONLOCALVIDMEM), F(DDSCAPS_MODEX) };
static const Flag f_sd[] = { F(DDSD_CAPS), F(DDSD_HEIGHT), F(DDSD_WIDTH), F(DDSD_PITCH), F(DDSD_BACKBUFFERCOUNT),
    F(DDSD_ZBUFFERBITDEPTH), F(DDSD_ALPHABITDEPTH), F(DDSD_LPSURFACE), F(DDSD_PIXELFORMAT), F(DDSD_CKDESTOVERLAY),
    F(DDSD_CKDESTBLT), F(DDSD_CKSRCOVERLAY), F(DDSD_CKSRCBLT), F(DDSD_MIPMAPCOUNT), F(DDSD_REFRESHRATE),
    F(DDSD_LINEARSIZE) };
static const Flag f_blt[] = { F(DDBLT_COLORFILL), F(DDBLT_DDFX), F(DDBLT_KEYDEST), F(DDBLT_KEYDESTOVERRIDE),
    F(DDBLT_KEYSRC), F(DDBLT_KEYSRCOVERRIDE), F(DDBLT_ROP), F(DDBLT_WAIT), F(DDBLT_DEPTHFILL), F(DDBLT_ASYNC) };
static const Flag f_lock[] = { F(DDLOCK_WAIT), F(DDLOCK_READONLY), F(DDLOCK_WRITEONLY), F(DDLOCK_NOSYSLOCK),
    F(DDLOCK_SURFACEMEMORYPTR) };
static const Flag f_ddbd[] = { F(DDBD_8), F(DDBD_16), F(DDBD_24), F(DDBD_32) };

static const char *fmt_pf(const DDPIXELFORMAT *pf)
{
    if (pf->dwFlags & DDPF_PALETTEINDEXED8) return fmt("PAL8(flags 0x%lx)", pf->dwFlags);
    if (pf->dwFlags & DDPF_RGB)
        return fmt("RGB%lu(r%lx g%lx b%lx a%lx flags 0x%lx)", pf->dwRGBBitCount, pf->dwRBitMask, pf->dwGBitMask,
                   pf->dwBBitMask, pf->dwRGBAlphaBitMask, pf->dwFlags);
    if (pf->dwFlags & DDPF_ZBUFFER) return fmt("Z%lu", pf->dwZBufferBitDepth);
    return fmt("pf(flags 0x%lx bits %lu)", pf->dwFlags, pf->dwRGBBitCount);
}

/* DDSURFACEDESC and DDSURFACEDESC2 share the offsets of every field read here. */
const char *fmt_sd(const void *p)
{
    const DDSURFACEDESC *d = p;
    if (!d) return "NULL";
    return fmt("{size %lu %s %lux%lu pitch %ld bb %lu caps %s pf %s surf %p}", d->dwSize,
               fmt_flags(d->dwFlags, f_sd, ARRAYSIZE(f_sd)), d->dwWidth, d->dwHeight, d->lPitch,
               d->dwBackBufferCount, fmt_flags(d->ddsCaps.dwCaps, f_caps, ARRAYSIZE(f_caps)),
               (d->dwFlags & DDSD_PIXELFORMAT) ? fmt_pf(&d->ddpfPixelFormat) : "-", d->lpSurface);
}

static const char *fmt_devdesc(const D3DDEVICEDESC *d)
{
    if (!d) return "NULL";
    return fmt("{flags 0x%lx color %lu devcaps 0x%lx render %s z %s tri.tex 0x%lx tri.filter 0x%lx "
               "tri.blend 0x%lx tri.shade 0x%lx tri.raster 0x%lx}", d->dwFlags, (DWORD)d->dcmColorModel,
               d->dwDevCaps, fmt_flags(d->dwDeviceRenderBitDepth, f_ddbd, 4),
               fmt_flags(d->dwDeviceZBufferBitDepth, f_ddbd, 4), d->dpcTriCaps.dwTextureCaps,
               d->dpcTriCaps.dwTextureFilterCaps, d->dpcTriCaps.dwTextureBlendCaps, d->dpcTriCaps.dwShadeCaps,
               d->dpcTriCaps.dwRasterCaps);
}

#define IIDN(x) { &x, #x }
static const struct { const GUID *g; const char *n; } iid_names[] = {
    IIDN(IID_IUnknown), IIDN(IID_IDirectDraw), IIDN(IID_IDirectDraw2), IIDN(IID_IDirectDraw4),
    IIDN(IID_IDirectDraw7), IIDN(IID_IDirectDrawSurface), IIDN(IID_IDirectDrawSurface2),
    IIDN(IID_IDirectDrawSurface3), IIDN(IID_IDirectDrawSurface4), IIDN(IID_IDirectDrawSurface7),
    IIDN(IID_IDirectDrawPalette), IIDN(IID_IDirectDrawClipper), IIDN(IID_IDirectDrawColorControl),
    IIDN(IID_IDirectDrawGammaControl), IIDN(IID_IDirect3D), IIDN(IID_IDirect3D2), IIDN(IID_IDirect3D3),
    IIDN(IID_IDirect3D7), IIDN(IID_IDirect3DDevice), IIDN(IID_IDirect3DDevice2), IIDN(IID_IDirect3DDevice3),
    IIDN(IID_IDirect3DDevice7), IIDN(IID_IDirect3DTexture), IIDN(IID_IDirect3DTexture2),
    IIDN(IID_IDirect3DViewport), IIDN(IID_IDirect3DViewport2), IIDN(IID_IDirect3DViewport3),
    IIDN(IID_IDirect3DMaterial), IIDN(IID_IDirect3DMaterial2), IIDN(IID_IDirect3DLight),
    IIDN(IID_IDirect3DRampDevice), IIDN(IID_IDirect3DRGBDevice), IIDN(IID_IDirect3DHALDevice),
    IIDN(IID_IDirect3DMMXDevice), IIDN(IID_IDirect3DRefDevice), IIDN(IID_IDirect3DNullDevice),
};

const char *iid_name(const GUID *g)
{
    if ((ULONG_PTR)g < 0x10000) return fmt_guid(g);
    for (int i = 0; i < ARRAYSIZE(iid_names); i++)
        if (IsEqualGUID(g, iid_names[i].g)) return iid_names[i].n + 4;
    return fmt_guid(g);
}

static int kind_for_iid(const GUID *g)
{
    static const struct { const GUID *g; int k; } map[] = {
        { &IID_IDirectDraw, K_DD1 }, { &IID_IDirectDraw2, K_DD2 }, { &IID_IDirectDraw4, K_DD4 },
        { &IID_IDirectDraw7, K_DD7 }, { &IID_IDirectDrawSurface, K_SURF1 }, { &IID_IDirectDrawSurface2, K_SURF2 },
        { &IID_IDirectDrawSurface3, K_SURF3 }, { &IID_IDirectDrawSurface4, K_SURF4 },
        { &IID_IDirectDrawSurface7, K_SURF7 }, { &IID_IDirectDrawPalette, K_PAL },
        { &IID_IDirectDrawClipper, K_CLIP }, { &IID_IDirect3D, K_D3D1 }, { &IID_IDirect3D2, K_D3D2 },
        { &IID_IDirect3DDevice2, K_DEV2 }, { &IID_IDirect3DViewport2, K_VP2 }, { &IID_IDirect3DTexture, K_TEX1 },
        { &IID_IDirect3DTexture2, K_TEX2 }, { &IID_IDirect3DMaterial2, K_MAT2 }, { &IID_IDirect3DLight, K_LIGHT },
    };
    if ((ULONG_PTR)g < 0x10000) return -1;
    for (int i = 0; i < ARRAYSIZE(map); i++)
        if (IsEqualGUID(g, map[i].g)) return map[i].k;
    return -1;
}

static const char *rs_name(DWORD s)
{
    static const char *const n[] = { 0, "TEXTUREHANDLE", "ANTIALIAS", "TEXTUREADDRESS", "TEXTUREPERSPECTIVE",
        "WRAPU", "WRAPV", "ZENABLE", "FILLMODE", "SHADEMODE", "LINEPATTERN", "MONOENABLE", "ROP2", "PLANEMASK",
        "ZWRITEENABLE", "ALPHATESTENABLE", "LASTPIXEL", "TEXTUREMAG", "TEXTUREMIN", "SRCBLEND", "DESTBLEND",
        "TEXTUREMAPBLEND", "CULLMODE", "ZFUNC", "ALPHAREF", "ALPHAFUNC", "DITHERENABLE", "ALPHABLENDENABLE",
        "FOGENABLE", "SPECULARENABLE", "ZVISIBLE", "SUBPIXEL", "SUBPIXELX", "STIPPLEDALPHA", "FOGCOLOR",
        "FOGTABLEMODE", "FOGSTART", "FOGEND", "FOGDENSITY", "STIPPLEENABLE", "EDGEANTIALIAS", "COLORKEYENABLE",
        "OLDALPHABLENDENABLE", "BORDERCOLOR", "TEXTUREADDRESSU", "TEXTUREADDRESSV", "MIPMAPLODBIAS", "ZBIAS",
        "RANGEFOGENABLE", "ANISOTROPY", "FLUSHBATCH", "TRANSLUCENTSORTINDEPENDENT" };
    return s < ARRAYSIZE(n) && n[s] ? n[s] : fmt("RS%lu", s);
}

static const char *fmt_vertex(DWORD vt, const void *v)
{
    if (!v) return "";
    if (vt == D3DVT_TLVERTEX) {
        const D3DTLVERTEX *t = v;
        return fmt(" v0{sx %.1f sy %.1f sz %.4f rhw %.4f col %08lx spec %08lx tu %.3f tv %.3f}", t->sx, t->sy,
                   t->sz, t->rhw, t->color, t->specular, t->tu, t->tv);
    }
    if (vt == D3DVT_LVERTEX) {
        const D3DLVERTEX *t = v;
        return fmt(" v0{%.2f %.2f %.2f col %08lx tu %.3f tv %.3f}", t->x, t->y, t->z, t->color, t->tu, t->tv);
    }
    const D3DVERTEX *t = v;
    return fmt(" v0{%.2f %.2f %.2f n %.2f %.2f %.2f tu %.3f tv %.3f}", t->x, t->y, t->z, t->nx, t->ny, t->nz,
               t->tu, t->tv);
}

/* Arguments (and for out-parameters, results) of the calls worth decoding. */
static const char *describe(const Call *c, HRESULT hr)
{
    const ULONG_PTR *a = c->a;
    const char *m = c->slot->name;
    int k = c->slot->kind;
    int ok = SUCCEEDED(hr);
    void **out;

    if (c->slot->op == OP_QI) return fmt("%s -> %p", iid_name((GUID *)a[0]), ok ? *(void **)a[1] : NULL);
    if (k <= K_DD7) {
        if (!strcmp(m, "SetCooperativeLevel")) return fmt("hwnd %p %s", (void *)a[0], fmt_flags((DWORD)a[1], f_scl, ARRAYSIZE(f_scl)));
        if (!strcmp(m, "SetDisplayMode"))
            return k == K_DD1 ? fmt("%lux%lux%lu", a[0], a[1], a[2]) : fmt("%lux%lux%lu refresh %lu flags 0x%lx", a[0], a[1], a[2], a[3], a[4]);
        if (!strcmp(m, "CreateSurface")) return fmt("%s -> %p", fmt_sd((void *)a[0]), ok ? *(void **)a[1] : NULL);
        if (!strcmp(m, "CreatePalette")) return fmt("flags 0x%lx -> %p", a[0], ok ? *(void **)a[2] : NULL);
        if (!strcmp(m, "CreateClipper")) return fmt("flags 0x%lx -> %p", a[0], ok ? *(void **)a[1] : NULL);
        if (!strcmp(m, "GetDisplayMode")) return ok ? fmt_sd((void *)a[0]) : "";
        if (!strcmp(m, "EnumDisplayModes")) return fmt("flags 0x%lx filter %s", a[0], fmt_sd((void *)a[1]));
        if (!strcmp(m, "GetAvailableVidMem"))
            return fmt("caps 0x%lx -> total %lu free %lu", a[0] ? ((DDSCAPS *)a[0])->dwCaps : 0,
                       ok && a[1] ? *(DWORD *)a[1] : 0, ok && a[2] ? *(DWORD *)a[2] : 0);
        if (!strcmp(m, "GetCaps")) {
            const DDCAPS *d = (DDCAPS *)a[0], *h = (DDCAPS *)a[1];
            return fmt("drv{caps 0x%lx caps2 0x%lx vid %lu free %lu sc 0x%lx} hel{caps 0x%lx sc 0x%lx}",
                       d ? d->dwCaps : 0, d ? d->dwCaps2 : 0, d ? d->dwVidMemTotal : 0, d ? d->dwVidMemFree : 0,
                       d ? d->ddsCaps.dwCaps : 0, h ? h->dwCaps : 0, h ? h->ddsCaps.dwCaps : 0);
        }
        if (!strcmp(m, "GetGDISurface")) return fmt("-> %p", ok ? *(void **)a[0] : NULL);
        return "";
    }
    if (k <= K_SURF7) {
        if (!strcmp(m, "Blt")) {
            const DDBLTFX *fx = (DDBLTFX *)a[4];
            return fmt("dst %s src %p %s %s%s", fmt_rect((RECT *)a[0]), (void *)a[1], fmt_rect((RECT *)a[2]),
                       fmt_flags((DWORD)a[3], f_blt, ARRAYSIZE(f_blt)),
                       fx && (a[3] & DDBLT_COLORFILL) ? fmt(" fill %08lx", fx->dwFillColor) : "");
        }
        if (!strcmp(m, "BltFast")) return fmt("at %lu,%lu src %p %s trans 0x%lx", a[0], a[1], (void *)a[2], fmt_rect((RECT *)a[3]), a[4]);
        if (!strcmp(m, "Flip")) return fmt("override %p flags 0x%lx", (void *)a[0], a[1]);
        if (!strcmp(m, "Lock")) return fmt("%s %s -> %s", fmt_rect((RECT *)a[0]), fmt_flags((DWORD)a[2], f_lock, ARRAYSIZE(f_lock)), ok ? fmt_sd((void *)a[1]) : "");
        if (!strcmp(m, "GetSurfaceDesc")) return ok ? fmt_sd((void *)a[0]) : "";
        if (!strcmp(m, "GetPixelFormat")) return ok ? fmt_pf((DDPIXELFORMAT *)a[0]) : "";
        if (!strcmp(m, "GetCaps")) return ok ? fmt_flags(((DDSCAPS *)a[0])->dwCaps, f_caps, ARRAYSIZE(f_caps)) : "";
        if (!strcmp(m, "GetAttachedSurface"))
            return fmt("%s -> %p", fmt_flags(((DDSCAPS *)a[0])->dwCaps, f_caps, ARRAYSIZE(f_caps)), ok ? *(void **)a[1] : NULL);
        if (!strcmp(m, "SetColorKey")) {
            const DDCOLORKEY *ck = (DDCOLORKEY *)a[1];
            return fmt("flags 0x%lx key %lx-%lx", a[0], ck ? ck->dwColorSpaceLowValue : 0, ck ? ck->dwColorSpaceHighValue : 0);
        }
        if (!strcmp(m, "GetDC")) return fmt("-> %p", ok ? *(void **)a[0] : NULL);
        if (!strcmp(m, "SetPalette") || !strcmp(m, "SetClipper") || !strcmp(m, "AddAttachedSurface") ||
            !strcmp(m, "ReleaseDC") || !strcmp(m, "Unlock"))
            return fmt("%p", (void *)a[0]);
        return "";
    }
    switch (k) {
    case K_PAL:
        if (!strcmp(m, "SetEntries") || !strcmp(m, "GetEntries")) return fmt("flags 0x%lx first %lu count %lu", a[0], a[1], a[2]);
        return "";
    case K_CLIP:
        if (!strcmp(m, "SetHWnd")) return fmt("flags 0x%lx hwnd %p", a[0], (void *)a[1]);
        return "";
    case K_D3D1: case K_D3D2:
        if (c->slot->op == OP_CREATEDEVICE) return fmt("%s surface %p -> %p", iid_name((GUID *)a[0]), (void *)a[1], ok ? *(void **)a[2] : NULL);
        out = (void **)a[0];
        if (c->slot->op >= OP_CREATELIGHT && c->slot->op <= OP_CREATEVIEWPORT) return fmt("-> %p", ok ? *out : NULL);
        return "";
    case K_DEV2:
        if (!strcmp(m, "SetRenderState") || !strcmp(m, "SetLightState")) return fmt("%s = %lu (0x%lx)", !strcmp(m, "SetRenderState") ? rs_name((DWORD)a[0]) : fmt("LS%lu", a[0]), a[1], a[1]);
        if (!strcmp(m, "GetRenderState")) return fmt("%s -> %lu", rs_name((DWORD)a[0]), ok ? *(DWORD *)a[1] : 0);
        if (!strcmp(m, "DrawPrimitive")) return fmt("prim %lu vt %lu count %lu flags 0x%lx%s", a[0], a[1], a[3], a[4], fmt_vertex((DWORD)a[1], (void *)a[2]));
        if (!strcmp(m, "DrawIndexedPrimitive")) return fmt("prim %lu vt %lu verts %lu indices %lu flags 0x%lx%s", a[0], a[1], a[3], a[5], a[6], fmt_vertex((DWORD)a[1], (void *)a[2]));
        if (!strcmp(m, "SetTransform")) {
            const D3DMATRIX *x = (D3DMATRIX *)a[1];
            return x ? fmt("type %lu diag %.3f %.3f %.3f %.3f row4 %.3f %.3f %.3f", a[0], x->_11, x->_22, x->_33, x->_44, x->_41, x->_42, x->_43) : "";
        }
        if (!strcmp(m, "GetCaps")) return ok ? fmt("hw %s hel %s", fmt_devdesc((D3DDEVICEDESC *)a[0]), fmt_devdesc((D3DDEVICEDESC *)a[1])) : "";
        if (!strcmp(m, "SetCurrentViewport") || !strcmp(m, "AddViewport")) return fmt("%p", (void *)a[0]);
        return "";
    case K_VP2:
        if (!strcmp(m, "SetViewport2")) {
            const D3DVIEWPORT2 *v = (D3DVIEWPORT2 *)a[0];
            return v ? fmt("%lu,%lu %lux%lu clip %.2f %.2f %.2f %.2f z %.2f-%.2f", v->dwX, v->dwY, v->dwWidth, v->dwHeight,
                           v->dvClipX, v->dvClipY, v->dvClipWidth, v->dvClipHeight, v->dvMinZ, v->dvMaxZ) : "";
        }
        if (!strcmp(m, "SetViewport")) {
            const D3DVIEWPORT *v = (D3DVIEWPORT *)a[0];
            return v ? fmt("%lu,%lu %lux%lu scale %.2f %.2f max %.2f %.2f z %.2f-%.2f", v->dwX, v->dwY, v->dwWidth, v->dwHeight,
                           v->dvScaleX, v->dvScaleY, v->dvMaxX, v->dvMaxY, v->dvMinZ, v->dvMaxZ) : "";
        }
        if (!strcmp(m, "Clear")) return fmt("count %lu first %s flags 0x%lx", a[0], a[0] ? fmt_rect((RECT *)a[1]) : "-", a[2]);
        if (!strcmp(m, "SetBackground")) return fmt("material %lu", a[0]);
        return "";
    case K_TEX1: case K_TEX2: case K_MAT2:
        if (!strcmp(m, "GetHandle")) return fmt("device %p -> %lu", (void *)a[0], ok ? *(DWORD *)a[1] : 0);
        if (!strcmp(m, "Load")) return fmt("from %p", (void *)a[0]);
        if (!strcmp(m, "SetMaterial")) {
            const D3DMATERIAL *mt = (D3DMATERIAL *)a[0];
            return mt ? fmt("diffuse %.2f %.2f %.2f %.2f ambient %.2f %.2f %.2f", mt->diffuse.r, mt->diffuse.g, mt->diffuse.b,
                            mt->diffuse.a, mt->ambient.r, mt->ambient.g, mt->ambient.b) : "";
        }
        return "";
    case K_LIGHT:
        if (!strcmp(m, "SetLight") && a[0]) return fmt("type %lu", (DWORD)((D3DLIGHT *)a[0])->dltType);
        return "";
    }
    return "";
}

/* ---- enumeration callbacks run in place of the game's ---- */

static HRESULT WINAPI enum_devices_cb(GUID *guid, LPSTR desc, LPSTR name, D3DDEVICEDESC *hw, D3DDEVICEDESC *hel, void *ctx)
{
    Call *c = ctx;
    HRESULT r = ((LPD3DENUMDEVICESCALLBACK)c->user_cb)(guid, desc, name, hw, hel, c->user_ctx);
    log_line("    device %s \"%s\" \"%s\" -> game returns %ld", iid_name(guid), name, desc, r);
    log_line("      hw  %s", fmt_devdesc(hw));
    log_line("      hel %s", fmt_devdesc(hel));
    return r;
}

static HRESULT WINAPI enum_texfmt_cb(DDSURFACEDESC *sd, void *ctx)
{
    Call *c = ctx;
    HRESULT r = ((LPD3DENUMTEXTUREFORMATSCALLBACK)c->user_cb)(sd, c->user_ctx);
    log_line("    texture format %s -> game returns %ld", fmt_pf(&sd->ddpfPixelFormat), r);
    return r;
}

/* Windows 11 lists only 32-bit modes. With SSW_ADD16=1 every 32-bit mode is offered first as RGB565 too. */
static HRESULT WINAPI enum_modes_cb(DDSURFACEDESC *sd, void *ctx)
{
    Call *c = ctx;
    static int add16 = -1;
    if (add16 < 0) add16 = GetEnvironmentVariableA("SSW_ADD16", NULL, 0) != 0;
    if (add16 && (sd->ddpfPixelFormat.dwFlags & DDPF_RGB) && sd->ddpfPixelFormat.dwRGBBitCount == 32) {
        DDSURFACEDESC m = *sd;
        m.lPitch = sd->dwWidth * 2;
        m.ddpfPixelFormat.dwRGBBitCount = 16;
        m.ddpfPixelFormat.dwRBitMask = 0xF800;
        m.ddpfPixelFormat.dwGBitMask = 0x07E0;
        m.ddpfPixelFormat.dwBBitMask = 0x001F;
        HRESULT r16 = ((LPDDENUMMODESCALLBACK)c->user_cb)(&m, c->user_ctx);
        log_line("    mode %lux%lu %s (added) -> game returns %ld", m.dwWidth, m.dwHeight, fmt_pf(&m.ddpfPixelFormat), r16);
        if (r16 == DDENUMRET_CANCEL) return r16;
    }
    HRESULT r = ((LPDDENUMMODESCALLBACK)c->user_cb)(sd, c->user_ctx);
    log_line("    mode %lux%lu %s refresh %lu -> game returns %ld", sd->dwWidth, sd->dwHeight,
             fmt_pf(&sd->ddpfPixelFormat), sd->dwRefreshRate, r);
    return r;
}

/* ---- the thunk target ---- */

void *__cdecl on_enter(ULONG_PTR *frame);
ULONG_PTR __cdecl on_leave(HRESULT hr);

/* Stack on entry: [slot][return address][this][args...]. The original method is called with
   [our return][this][args...]; being __stdcall it removes this and the arguments itself. */
static __declspec(naked) void generic_entry(void)
{
    __asm {
        push esp
        call on_enter
        add esp, 4
        add esp, 8
        call eax
        push edx
        push eax
        push eax
        call on_leave
        add esp, 4
        mov ecx, eax
        pop eax
        pop edx
        jmp ecx
    }
}

void *__cdecl on_enter(ULONG_PTR *frame)
{
    Slot *s = (Slot *)frame[0];
    if (t_depth >= MAX_DEPTH) {
        log_line("FATAL: hooked call depth over %d", MAX_DEPTH);
        ExitProcess(3);
    }
    Call *c = &t_calls[t_depth++];
    c->slot = s;
    c->ret = frame[1];
    c->self = (void *)frame[2];
    memcpy(c->a, frame + 3, sizeof c->a);
    InterlockedIncrement(&s->count);

    ULONG_PTR *args = frame + 3;
    switch (s->op) {
    case OP_ENUMDEVICES:
    case OP_ENUMTEXFORMATS:
        c->user_cb = (void *)args[0];
        c->user_ctx = (void *)args[1];
        args[0] = (ULONG_PTR)(s->op == OP_ENUMDEVICES ? (void *)enum_devices_cb : (void *)enum_texfmt_cb);
        args[1] = (ULONG_PTR)c;
        break;
    case OP_ENUMMODES:
        if (s->kind == K_DD1 || s->kind == K_DD2) {
            c->user_cb = (void *)args[3];
            c->user_ctx = (void *)args[2];
            args[3] = (ULONG_PTR)enum_modes_cb;
            args[2] = (ULONG_PTR)c;
        }
        break;
    }
    return s->orig;
}

ULONG_PTR __cdecl on_leave(HRESULT hr)
{
    Call *c = &t_calls[--t_depth];
    Slot *s = c->slot;
    const ULONG_PTR *a = c->a;
    int k = s->kind;

    if (SUCCEEDED(hr)) {
        switch (s->op) {
        case OP_QI: {
            int nk = kind_for_iid((GUID *)a[0]);
            if (nk >= 0) hook_object(*(void **)a[1], nk);
            break;
        }
        case OP_CREATESURFACE:
            hook_object(*(void **)a[1], k == K_DD7 ? K_SURF7 : k == K_DD4 ? K_SURF4 : K_SURF1);
            break;
        case OP_GETGDISURFACE:
            hook_object(*(void **)a[0], k == K_DD7 ? K_SURF7 : k == K_DD4 ? K_SURF4 : K_SURF1);
            break;
        case OP_GETATTACHED: hook_object(*(void **)a[1], k); break;
        case OP_CREATEPALETTE: hook_object(*(void **)a[2], K_PAL); break;
        case OP_CREATECLIPPER: hook_object(*(void **)a[1], K_CLIP); break;
        case OP_GETCLIPPER: hook_object(*(void **)a[0], K_CLIP); break;
        case OP_GETPALETTE: hook_object(*(void **)a[0], K_PAL); break;
        case OP_CREATELIGHT: hook_object(*(void **)a[0], K_LIGHT); break;
        case OP_CREATEMATERIAL: if (k == K_D3D2) hook_object(*(void **)a[0], K_MAT2); break;
        case OP_CREATEVIEWPORT: if (k == K_D3D2) hook_object(*(void **)a[0], K_VP2); break;
        case OP_CREATEDEVICE: hook_object(*(void **)a[2], K_DEV2); break;
        case OP_GETD3D: hook_object(*(void **)a[0], K_D3D2); break;
        case OP_GETVIEWPORT: hook_object(*(void **)a[0], K_VP2); break;
        }
    }

    if (g_limit < 0) {
        char v[16];
        g_limit = GetEnvironmentVariableA("SSW_LIMIT", v, sizeof v) ? atol(v) : 30;
    }
    if (s->count <= g_limit || FAILED(hr) || s->op != OP_NONE)
        log_line("%*s%s::%s(%p) %s => 0x%08lx", t_depth * 2, "", kinds[k].name, s->name, c->self,
                 describe(c, hr), (unsigned long)hr);
    return c->ret;
}

void hook_object(void *obj, int kind)
{
    if (!obj || kind < 0) return;
    void **vt = *(void ***)obj;
    const KindInfo *ki = &kinds[kind];

    AcquireSRWLockExclusive(&g_lock);
    for (int i = 0; i < g_nvtables; i++)
        if (g_vtables[i] == vt) {
            ReleaseSRWLockExclusive(&g_lock);
            return;
        }
    if (!g_thunks) g_thunks = VirtualAlloc(NULL, 1 << 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    DWORD old;
    if (g_nvtables == ARRAYSIZE(g_vtables) || g_nslots + ki->count > MAX_SLOTS ||
        g_thunk_used + 10 * ki->count > (1 << 16) ||
        !VirtualProtect(vt, ki->count * sizeof(void *), PAGE_READWRITE, &old)) {
        ReleaseSRWLockExclusive(&g_lock);
        log_line("cannot hook %s vtable %p", ki->name, vt);
        return;
    }
    for (int i = 0; i < ki->count; i++) {
        Slot *s = &g_slots[g_nslots++];
        s->kind = kind;
        s->slot = i;
        s->name = ki->methods[i];
        s->op = op_for(kind, s->name);
        s->orig = vt[i];
        BYTE *t = g_thunks + g_thunk_used;
        g_thunk_used += 10;
        t[0] = 0x68; /* push imm32 */
        *(Slot **)(t + 1) = s;
        t[5] = 0xE9; /* jmp rel32 */
        *(INT32 *)(t + 6) = (INT32)((BYTE *)generic_entry - (t + 10));
        vt[i] = t;
    }
    VirtualProtect(vt, ki->count * sizeof(void *), old, &old);
    FlushInstructionCache(GetCurrentProcess(), g_thunks, g_thunk_used);
    g_vtables[g_nvtables++] = vt;
    ReleaseSRWLockExclusive(&g_lock);
    log_line("hooked %s vtable %p (object %p, %d methods)", ki->name, vt, obj, ki->count);
}

void hook_summary(const char *why)
{
    log_line("---- call counts (%s) ----", why);
    for (LONG i = 0; i < g_nslots; i++)
        if (g_slots[i].count) log_line("  %s::%s %ld", kinds[g_slots[i].kind].name, g_slots[i].name, g_slots[i].count);
}

void hook_dump_thread_calls(void)
{
    for (int i = t_depth - 1; i >= 0; i--)
        log_line("  in %s::%s(%p) called from %p", kinds[t_calls[i].slot->kind].name, t_calls[i].slot->name,
                 t_calls[i].self, (void *)t_calls[i].ret);
}
