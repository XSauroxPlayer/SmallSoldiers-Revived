/* Software Direct3D 5 pipeline: transform, lighting, clipping, rasterization into 16-bit RGB565
   render targets with a 16-bit z-buffer. Pixel centers are at integer coordinates, as in Direct3D. */
#include "dd.h"
#include "gpu.h"
#include <math.h>
#include <stdlib.h>

/* One vertex on its way through the pipeline. Before projection x,y,z,w are clip coordinates; after it
   they are screen x, y, z and 1/w. Colors are 0..255, fog is 0..1 (1 = no fog). */
typedef struct {
    float x, y, z, w;
    float r, g, b, a;
    float sr, sg, sb, fog;
    float u, v;
} V;
#define NATTR 16
typedef char gpu_reads_V_as_it_is[sizeof(V) == GPU_VERTEX_FLOATS * sizeof(float) ? 1 : -1];

typedef struct {
    Device *dev;
    Surface *rt;
    BYTE *bits;                 /* where we draw: the target, or its high-resolution copy */
    int pitch;
    int k;                      /* render scale */
    WORD *zb;
    int zpitch;                 /* in WORDs */
    int cx0, cy0, cx1, cy1;     /* scissor: viewport inside the target, exclusive max */
    /* viewport transform */
    BOOL v2;
    float vx, vy, vw, vh, clipx, clipy, clipw, cliph, minz, maxz, scalex, scaley;
    /* pixel state */
    Surface *tex;
    const DWORD *texels;
    const BYTE *keyed;
    int tw, th, tw_mask, th_mask;
    BOOL tex_alpha, bilinear;
    int addru, addrv;
    int tblend;
    BOOL zenable, zwrite;
    int zfunc;
    BOOL blend;
    int srcb, dstb;
    BOOL atest;
    int afunc, aref;
    BOOL spec, fog;
    int fogr, fogg, fogb;
    BOOL flat;
    int cull;
    int queued;                 /* index of this state in the triangle queue, -1 = not there yet */
} Ctx;

static __forceinline int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
static __forceinline int ifloor(float f) { int i = (int)f; return i - (f < (float)i); }

/* ---- textures ---- */

static int mask_shift(DWORD m) { int s = 0; if (!m) return 0; while (!(m & 1)) { m >>= 1; s++; } return s; }

static DWORD channel(DWORD raw, DWORD mask)
{
    if (!mask) return 255;
    int sh = mask_shift(mask);
    DWORD max = mask >> sh;
    return ((raw & mask) >> sh) * 255 / max;
}

static BOOL texture_prepare(Surface *t)
{
    DWORD palver = t->pal ? t->pal->version + 1 : 0;
    if (t->tex_argb && t->tex_version == t->version && t->tex_pal_version == palver) return TRUE;
    if (!t->buf.bits) return FALSE;
    raster_flush();
    int n = t->w * t->h;
    if (!t->tex_argb) t->tex_argb = malloc(n * 4);
    BOOL key = (t->ck_flags & DDCKEY_SRCBLT) != 0;
    if (key && !t->tex_keyed) t->tex_keyed = malloc(n);
    if (!key) { free(t->tex_keyed); t->tex_keyed = NULL; }
    const DDPIXELFORMAT *pf = &t->pf;
    t->tex_alpha = (pf->dwFlags & DDPF_ALPHAPIXELS) && pf->dwRGBAlphaBitMask;
    DWORD lo = t->ck_src.dwColorSpaceLowValue, hi = max(t->ck_src.dwColorSpaceHighValue, lo);
    for (int y = 0; y < t->h; y++) {
        const BYTE *row = t->buf.bits + y * t->pitch;
        for (int x = 0; x < t->w; x++) {
            DWORD raw, argb;
            if (t->bpp == 8) {
                raw = row[x];
                PALETTEENTRY e = t->pal ? t->pal->entries[raw] : (PALETTEENTRY){ (BYTE)raw, (BYTE)raw, (BYTE)raw, 0 };
                argb = 0xFF000000 | e.peRed << 16 | e.peGreen << 8 | e.peBlue;
            } else {
                raw = t->bpp == 16 ? ((const WORD *)row)[x] : ((const DWORD *)row)[x];
                DWORD a = t->tex_alpha ? channel(raw, pf->dwRGBAlphaBitMask) : 255;
                argb = a << 24 | channel(raw, pf->dwRBitMask) << 16 | channel(raw, pf->dwGBitMask) << 8 | channel(raw, pf->dwBBitMask);
            }
            t->tex_argb[y * t->w + x] = argb;
            if (key) t->tex_keyed[y * t->w + x] = raw >= lo && raw <= hi;
        }
    }
    t->tex_version = t->version;
    t->tex_pal_version = palver;
    return TRUE;
}

static __forceinline int wrap_coord(int i, int size, int mask, int mode)
{
    if (mode == D3DTADDRESS_CLAMP) return clampi(i, 0, size - 1);
    if (mode == D3DTADDRESS_MIRROR) {
        int p = i & (2 * size - 1);
        if (mask < 0) { p = i % (2 * size); if (p < 0) p += 2 * size; }
        return p < size ? p : 2 * size - 1 - p;
    }
    if (mask >= 0) return i & mask;
    i %= size;
    return i < 0 ? i + size : i;
}

/* ARGB of the texture at (u, v); FALSE if the texel is color-keyed out. */
static __forceinline BOOL sample(const Ctx *c, float u, float v, DWORD *out)
{
    float fu = u * c->tw, fv = v * c->th;
    if (!c->bilinear) {
        int x = wrap_coord(ifloor(fu), c->tw, c->tw_mask, c->addru), y = wrap_coord(ifloor(fv), c->th, c->th_mask, c->addrv);
        int i = y * c->tw + x;
        if (c->keyed && c->keyed[i]) return FALSE;
        *out = c->texels[i];
        return TRUE;
    }
    fu -= 0.5f;
    fv -= 0.5f;
    int x0 = ifloor(fu), y0 = ifloor(fv);
    int wx = (int)((fu - x0) * 256), wy = (int)((fv - y0) * 256);
    int xa = wrap_coord(x0, c->tw, c->tw_mask, c->addru), xb = wrap_coord(x0 + 1, c->tw, c->tw_mask, c->addru);
    int ya = wrap_coord(y0, c->th, c->th_mask, c->addrv), yb = wrap_coord(y0 + 1, c->th, c->th_mask, c->addrv);
    if (c->keyed) { /* nearest texel decides transparency */
        int nx = wx < 128 ? xa : xb, ny = wy < 128 ? ya : yb;
        if (c->keyed[ny * c->tw + nx]) return FALSE;
    }
    DWORD t00 = c->texels[ya * c->tw + xa], t10 = c->texels[ya * c->tw + xb];
    DWORD t01 = c->texels[yb * c->tw + xa], t11 = c->texels[yb * c->tw + xb];
    DWORD r = 0;
    for (int sh = 0; sh < 32; sh += 8) {
        int a = (t00 >> sh) & 255, b = (t10 >> sh) & 255, cc = (t01 >> sh) & 255, d = (t11 >> sh) & 255;
        int top = a * 256 + (b - a) * wx, bot = cc * 256 + (d - cc) * wx;
        int val = (top * 256 + (bot - top) * wy) >> 16;
        r |= (DWORD)clampi(val, 0, 255) << sh;
    }
    *out = r;
    return TRUE;
}

/* ---- pixels ---- */

static __forceinline BOOL compare(int func, int a, int b)
{
    switch (func) {
    case D3DCMP_NEVER: return FALSE;
    case D3DCMP_LESS: return a < b;
    case D3DCMP_EQUAL: return a == b;
    case D3DCMP_LESSEQUAL: return a <= b;
    case D3DCMP_GREATER: return a > b;
    case D3DCMP_NOTEQUAL: return a != b;
    case D3DCMP_GREATEREQUAL: return a >= b;
    default: return TRUE;
    }
}

static __forceinline void blend_factor(int f, int sr, int sg, int sb, int sa, int dr, int dg, int db, int *fr, int *fg, int *fb)
{
    switch (f) {
    case D3DBLEND_ZERO: *fr = *fg = *fb = 0; break;
    case D3DBLEND_SRCCOLOR: *fr = sr; *fg = sg; *fb = sb; break;
    case D3DBLEND_INVSRCCOLOR: *fr = 255 - sr; *fg = 255 - sg; *fb = 255 - sb; break;
    case D3DBLEND_SRCALPHA: case D3DBLEND_BOTHSRCALPHA: *fr = *fg = *fb = sa; break;
    case D3DBLEND_INVSRCALPHA: case D3DBLEND_BOTHINVSRCALPHA: *fr = *fg = *fb = 255 - sa; break;
    case D3DBLEND_DESTALPHA: *fr = *fg = *fb = 255; break;      /* the target has no alpha */
    case D3DBLEND_INVDESTALPHA: *fr = *fg = *fb = 0; break;
    case D3DBLEND_DESTCOLOR: *fr = dr; *fg = dg; *fb = db; break;
    case D3DBLEND_INVDESTCOLOR: *fr = 255 - dr; *fg = 255 - dg; *fb = 255 - db; break;
    case D3DBLEND_SRCALPHASAT: *fr = *fg = *fb = min(sa, 255); break;
    default: *fr = *fg = *fb = 255; break;                     /* D3DBLEND_ONE */
    }
}

/* A: z, rhw, u*rhw, v*rhw, r, g, b, a, sr, sg, sb, fog (see attr layout in setup) */
enum { AZ, AW, AU, AV, AR, AG, AB, AA, ASR, ASG, ASB, AF, NA };

static __forceinline void shade(const Ctx *c, int x, int y, const float *A)
{
    WORD *zp = NULL;
    int zi = 0;
    if (c->zb) {
        zi = clampi((int)(A[AZ] * 65535.0f), 0, 65535);
        zp = c->zb + y * c->zpitch + x;
        if (c->zenable && !compare(c->zfunc, zi, *zp)) return;
    }
    int r = clampi((int)A[AR], 0, 255), g = clampi((int)A[AG], 0, 255), b = clampi((int)A[AB], 0, 255), a = clampi((int)A[AA], 0, 255);
    if (c->texels) {
        float iw = 1.0f / A[AW];
        DWORD t;
        if (!sample(c, A[AU] * iw, A[AV] * iw, &t)) return;
        int ta = t >> 24, tr = (t >> 16) & 255, tg = (t >> 8) & 255, tb = t & 255;
        switch (c->tblend) {
        case D3DTBLEND_DECAL: case D3DTBLEND_COPY: case D3DTBLEND_DECALMASK:
            r = tr; g = tg; b = tb; a = ta; break;
        case D3DTBLEND_DECALALPHA:
            r = (r * (255 - ta) + tr * ta) / 255; g = (g * (255 - ta) + tg * ta) / 255; b = (b * (255 - ta) + tb * ta) / 255; break;
        case D3DTBLEND_MODULATEALPHA:
            r = r * tr / 255; g = g * tg / 255; b = b * tb / 255; a = a * ta / 255; break;
        case D3DTBLEND_ADD:
            r = min(255, r + tr); g = min(255, g + tg); b = min(255, b + tb); break;
        default: /* MODULATE, MODULATEMASK */
            r = r * tr / 255; g = g * tg / 255; b = b * tb / 255;
            if (c->tex_alpha) a = ta;
            break;
        }
    }
    if (c->spec) {
        r = min(255, r + clampi((int)A[ASR], 0, 255));
        g = min(255, g + clampi((int)A[ASG], 0, 255));
        b = min(255, b + clampi((int)A[ASB], 0, 255));
    }
    if (c->fog) {
        int f = clampi((int)(A[AF] * 256), 0, 256);
        r = (r * f + c->fogr * (256 - f)) >> 8;
        g = (g * f + c->fogg * (256 - f)) >> 8;
        b = (b * f + c->fogb * (256 - f)) >> 8;
    }
    if (c->atest && !compare(c->afunc, a, c->aref)) return;
    WORD *p = (WORD *)(c->bits + y * c->pitch) + x;
    if (c->blend) {
        WORD d = *p;
        int dr = (d >> 11) << 3 | (d >> 13), dg = ((d >> 5) & 63) << 2 | ((d >> 9) & 3), db = (d & 31) << 3 | ((d >> 2) & 7);
        int sfr, sfg, sfb, dfr, dfg, dfb;
        int sb_ = c->srcb, db_ = c->dstb;
        if (sb_ == D3DBLEND_BOTHSRCALPHA) db_ = D3DBLEND_INVSRCALPHA;
        if (sb_ == D3DBLEND_BOTHINVSRCALPHA) db_ = D3DBLEND_SRCALPHA;
        blend_factor(sb_, r, g, b, a, dr, dg, db, &sfr, &sfg, &sfb);
        blend_factor(db_, r, g, b, a, dr, dg, db, &dfr, &dfg, &dfb);
        r = min(255, (r * sfr + dr * dfr) / 255);
        g = min(255, (g * sfg + dg * dfg) / 255);
        b = min(255, (b * sfb + db * dfb) / 255);
    }
    *p = rgb_to_565(r, g, b);
    if (zp && c->zwrite) *zp = (WORD)zi;
}

/* ---- triangles ---- */

static void to_attrs(const V *v, float *A)
{
    A[AZ] = v->z; A[AW] = v->w; A[AU] = v->u * v->w; A[AV] = v->v * v->w;
    A[AR] = v->r; A[AG] = v->g; A[AB] = v->b; A[AA] = v->a;
    A[ASR] = v->sr; A[ASG] = v->sg; A[ASB] = v->sb; A[AF] = v->fog;
}

/* screen-space triangle (x, y, z, rhw) */
/* Triangles are not drawn at once: they wait in a queue, already set up, until something needs the pixels
   (a flip, a lock, a blit, a clear...). Then every thread draws all of them, in order, on its own bands of
   rows, so each pixel still gets the triangles in the order the game sent them. */
typedef struct {
    int ctx;                    /* its state, in queue.ctx */
    int y_start, y_end;         /* rows, clipped */
    float x0, y0;               /* the first vertex: the attributes start there */
    float tx, ty, mx, my, bx, by; /* the vertices sorted by y */
    float A0[NA], dx[NA], dy[NA];
} Tri;

static struct {
    Ctx *ctx;
    int nctx, ctx_cap;
    Tri *tri;
    int ntri, tri_cap;
} queue;

#define BAND 4                  /* rows in a band; thread w draws bands w, w + n, w + 2n... */
#define QUEUE_MAX 65536

static int g_nthreads;
static HANDLE g_start[64], g_done;
static volatile LONG g_pending;

static void draw_span(const Ctx *c, const Tri *t, int y)
{
    float fy = (float)y;
    float xl = t->tx + (fy - t->ty) * (t->bx - t->tx) / (t->by - t->ty);
    float xr;
    if (fy < t->my) xr = t->my > t->ty ? t->tx + (fy - t->ty) * (t->mx - t->tx) / (t->my - t->ty) : t->mx;
    else xr = t->by > t->my ? t->mx + (fy - t->my) * (t->bx - t->mx) / (t->by - t->my) : t->mx;
    if (xr < xl) { float s = xl; xl = xr; xr = s; }
    int x_start = max(c->cx0, (int)ceilf(xl)), x_end = min(c->cx1, (int)ceilf(xr));
    if (x_start >= x_end) return;
    float A[NA], ox = x_start - t->x0, oy = fy - t->y0;
    for (int k = 0; k < NA; k++) A[k] = t->A0[k] + t->dx[k] * ox + t->dy[k] * oy;
    for (int x = x_start; x < x_end; x++) {
        shade(c, x, y, A);
        for (int k = 0; k < NA; k++) A[k] += t->dx[k];
    }
}

/* draws the queued triangles on the bands of thread w of n */
static void draw_bands(int w, int n)
{
    for (int i = 0; i < queue.ntri; i++) {
        const Tri *t = &queue.tri[i];
        const Ctx *c = &queue.ctx[t->ctx];
        int y = t->y_start;
        while (y < t->y_end) {
            int band = y / BAND, skip = (w - band % n + n) % n;
            if (skip) {
                y = (band + skip) * BAND;
                continue;
            }
            int band_end = min(t->y_end, (band + 1) * BAND);
            for (; y < band_end; y++) draw_span(c, t, y);
            y = (band + n) * BAND;
        }
    }
}

static DWORD WINAPI raster_thread(void *arg)
{
    int w = (int)(INT_PTR)arg;
    for (;;) {
        WaitForSingleObject(g_start[w], INFINITE);
        draw_bands(w, g_nthreads);
        if (!InterlockedDecrement(&g_pending)) SetEvent(g_done);
    }
}

static void start_threads(void)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    g_nthreads = min((int)si.dwNumberOfProcessors, ARRAYSIZE(g_start));
    g_done = CreateEventA(NULL, FALSE, FALSE, NULL);
    for (int w = 1; w < g_nthreads; w++) {
        g_start[w] = CreateEventA(NULL, FALSE, FALSE, NULL);
        HANDLE h = CreateThread(NULL, 0, raster_thread, (void *)(INT_PTR)w, 0, NULL);
        if (!h) {
            g_nthreads = w;
            break;
        }
        CloseHandle(h);
    }
    log_line("rasterizer: %d threads", g_nthreads);
}

void raster_flush(void)
{
    if (!queue.ntri) {
        queue.nctx = 0;
        return;
    }
    if (!g_nthreads) start_threads();
    if (g_nthreads > 1 && queue.ntri >= 16) {
        g_pending = g_nthreads - 1;
        for (int w = 1; w < g_nthreads; w++) SetEvent(g_start[w]);
        draw_bands(0, g_nthreads);
        WaitForSingleObject(g_done, INFINITE);
    } else {
        draw_bands(0, 1);
    }
    queue.ntri = queue.nctx = 0;
}

/* the state of the draw being queued: c->queued is its index, or -1 before its first triangle */
static int queue_ctx(Ctx *c)
{
    if (c->queued >= 0) return c->queued;
    if (queue.nctx == queue.ctx_cap) {
        queue.ctx_cap = queue.ctx_cap ? queue.ctx_cap * 2 : 256;
        queue.ctx = realloc(queue.ctx, queue.ctx_cap * sizeof *queue.ctx);
    }
    c->queued = queue.nctx++;
    queue.ctx[c->queued] = *c;
    return c->queued;
}

/* GPU back end: the vertices of the current draw call, sent in one go at its end */
static struct {
    BOOL on;
    V *v;
    int n, cap;
} gq;

static void gpu_add(const V *v)
{
    if (gq.n == gq.cap) {
        gq.cap = gq.cap ? gq.cap * 2 : 4096;
        gq.v = realloc(gq.v, gq.cap * sizeof *gq.v);
    }
    gq.v[gq.n++] = *v;
}

static void draw_triangle(Ctx *c, const V *v0, const V *v1, const V *v2)
{
    float area = (v1->x - v0->x) * (v2->y - v0->y) - (v2->x - v0->x) * (v1->y - v0->y);
    if (area == 0 || !_finite(area)) return;
    if (c->cull == D3DCULL_CCW && area < 0) return;
    if (c->cull == D3DCULL_CW && area > 0) return;

    /* sort by y */
    const V *t = v0, *m = v1, *b = v2, *tmp;
    if (m->y < t->y) { tmp = t; t = m; m = tmp; }
    if (b->y < t->y) { tmp = t; t = b; b = tmp; }
    if (b->y < m->y) { tmp = m; m = b; b = tmp; }
    int y_start = max(c->cy0, (int)ceilf(t->y)), y_end = min(c->cy1, (int)ceilf(b->y));
    if (y_start >= y_end) return;
    if (gq.on) {
        gpu_add(v0);
        gpu_add(v1);
        gpu_add(v2);
        return;
    }

    if (queue.ntri >= QUEUE_MAX) {
        raster_flush();
        c->queued = -1;
    }
    int ci = queue_ctx(c);
    if (queue.ntri == queue.tri_cap) {
        queue.tri_cap = queue.tri_cap ? queue.tri_cap * 2 : 1024;
        queue.tri = realloc(queue.tri, queue.tri_cap * sizeof *queue.tri);
    }
    Tri *q = &queue.tri[queue.ntri++];
    q->ctx = ci;
    q->y_start = y_start;
    q->y_end = y_end;
    q->x0 = v0->x; q->y0 = v0->y;
    q->tx = t->x; q->ty = t->y; q->mx = m->x; q->my = m->y; q->bx = b->x; q->by = b->y;

    float A1[NA], A2[NA];
    to_attrs(v0, q->A0); to_attrs(v1, A1); to_attrs(v2, A2);
    float ex1 = v1->x - v0->x, ey1 = v1->y - v0->y, ex2 = v2->x - v0->x, ey2 = v2->y - v0->y;
    for (int k = 0; k < NA; k++) {
        float d1 = A1[k] - q->A0[k], d2 = A2[k] - q->A0[k];
        q->dx[k] = (d1 * ey2 - d2 * ey1) / area;
        q->dy[k] = (d2 * ex1 - d1 * ex2) / area;
    }
    if (c->flat) /* flat shading: the first vertex's colors */
        for (int k = AR; k <= ASB; k++) q->dx[k] = q->dy[k] = 0;
}

static void draw_line(const Ctx *c, const V *a, const V *b)
{
    if (gq.on) {
        gpu_add(a);
        gpu_add(b);
        return;
    }
    raster_flush();
    float dx = b->x - a->x, dy = b->y - a->y;
    int n = (int)ceilf(max(fabsf(dx), fabsf(dy)));
    if (n <= 0) n = 1;
    float A0[NA], A1[NA], A[NA];
    to_attrs(a, A0);
    to_attrs(b, A1);
    for (int i = 0; i < n; i++) {
        float t = (float)i / n;
        int x = (int)floorf(a->x + dx * t + 0.5f), y = (int)floorf(a->y + dy * t + 0.5f);
        if (x < c->cx0 || x >= c->cx1 || y < c->cy0 || y >= c->cy1) continue;
        for (int k = 0; k < NA; k++) A[k] = A0[k] + (A1[k] - A0[k]) * t;
        shade(c, x, y, A);
    }
}

static void draw_point(const Ctx *c, const V *a)
{
    if (gq.on) {
        gpu_add(a);
        return;
    }
    raster_flush();
    int x = (int)floorf(a->x + 0.5f), y = (int)floorf(a->y + 0.5f);
    if (x < c->cx0 || x >= c->cx1 || y < c->cy0 || y >= c->cy1) return;
    float A[NA];
    to_attrs(a, A);
    shade(c, x, y, A);
}

/* ---- setup ---- */

/* hires: draw at the render scale (FALSE: only compute, as TransformVertices does) */
static BOOL setup(Ctx *c, Device *d, BOOL hires)
{
    memset(c, 0, sizeof *c);
    c->queued = -1;
    c->dev = d;
    c->rt = d->target;
    if (!c->rt || c->rt->bpp != 16 || !c->rt->buf.bits) return FALSE;
    Surface *z = c->rt->zbuffer;
    if (hires && g_gpu && (c->k = gpu_target_begin(c->rt)) > 0) {
        gq.on = TRUE; /* nothing drawn on the CPU: no bits, no z */
    } else {
        gq.on = FALSE;
        c->k = hires ? surface_hires(c->rt) : 1;
        c->bits = c->k > 1 ? (BYTE *)c->rt->buf.hi : c->rt->buf.bits;
        c->pitch = c->k > 1 ? c->rt->w * c->k * 2 : c->rt->pitch;
    }
    if (!gq.on && z && z->zbits && z->w >= c->rt->w && z->h >= c->rt->h) {
        c->zb = c->k > 1 ? surface_hires_z(z, c->k) : z->zbits;
        c->zpitch = c->k > 1 ? z->w * c->k : z->pitch / 2;
    }
    Viewport *vp = d->current;
    if (vp) {
        c->v2 = vp->is_v2;
        c->vx = (float)vp->v2.dwX; c->vy = (float)vp->v2.dwY; c->vw = (float)vp->v2.dwWidth; c->vh = (float)vp->v2.dwHeight;
        c->clipx = vp->v2.dvClipX; c->clipy = vp->v2.dvClipY; c->clipw = vp->v2.dvClipWidth; c->cliph = vp->v2.dvClipHeight;
        c->minz = vp->v2.dvMinZ; c->maxz = vp->v2.dvMaxZ;
        c->scalex = vp->v1.dvScaleX; c->scaley = vp->v1.dvScaleY;
        c->cx0 = max(0, (int)vp->v2.dwX); c->cy0 = max(0, (int)vp->v2.dwY);
        c->cx1 = min(c->rt->w, (int)(vp->v2.dwX + vp->v2.dwWidth)); c->cy1 = min(c->rt->h, (int)(vp->v2.dwY + vp->v2.dwHeight));
        if (c->cx1 <= c->cx0 || c->cy1 <= c->cy0) { c->cx0 = c->cy0 = 0; c->cx1 = c->rt->w; c->cy1 = c->rt->h; }
    } else {
        c->vw = (float)c->rt->w; c->vh = (float)c->rt->h;
        c->v2 = TRUE; c->clipx = -1; c->clipy = 1; c->clipw = 2; c->cliph = 2; c->maxz = 1;
        c->cx1 = c->rt->w; c->cy1 = c->rt->h;
    }
    if (c->maxz <= c->minz) { c->minz = 0; c->maxz = 1; }
    c->cx0 *= c->k; c->cy0 *= c->k; c->cx1 *= c->k; c->cy1 *= c->k;

    const DWORD *rs = d->rs;
    Surface *t = texture_from_handle(rs[D3DRENDERSTATE_TEXTUREHANDLE]);
    if (t && texture_prepare(t)) {
        c->tex = t;
        c->texels = t->tex_argb;
        c->keyed = rs[D3DRENDERSTATE_COLORKEYENABLE] ? t->tex_keyed : NULL;
        c->tw = t->w;
        c->th = t->h;
        c->tw_mask = (t->w & (t->w - 1)) ? -1 : t->w - 1;
        c->th_mask = (t->h & (t->h - 1)) ? -1 : t->h - 1;
        c->tex_alpha = t->tex_alpha;
        c->bilinear = rs[D3DRENDERSTATE_TEXTUREMAG] == D3DFILTER_LINEAR || rs[D3DRENDERSTATE_TEXTUREMAG] >= D3DFILTER_MIPLINEAR;
        c->addru = rs[D3DRENDERSTATE_TEXTUREADDRESSU];
        c->addrv = rs[D3DRENDERSTATE_TEXTUREADDRESSV];
        c->tblend = rs[D3DRENDERSTATE_TEXTUREMAPBLEND];
    }
    c->zenable = rs[D3DRENDERSTATE_ZENABLE] != 0;
    c->zwrite = rs[D3DRENDERSTATE_ZWRITEENABLE] != 0 && c->zenable;
    c->zfunc = rs[D3DRENDERSTATE_ZFUNC];
    if (!c->zenable) c->zb = NULL;
    c->blend = rs[D3DRENDERSTATE_ALPHABLENDENABLE] != 0;
    c->srcb = rs[D3DRENDERSTATE_SRCBLEND];
    c->dstb = rs[D3DRENDERSTATE_DESTBLEND];
    c->atest = rs[D3DRENDERSTATE_ALPHATESTENABLE] != 0;
    c->afunc = rs[D3DRENDERSTATE_ALPHAFUNC];
    c->aref = rs[D3DRENDERSTATE_ALPHAREF] & 255;
    c->spec = rs[D3DRENDERSTATE_SPECULARENABLE] != 0;
    c->fog = rs[D3DRENDERSTATE_FOGENABLE] != 0;
    DWORD fc = rs[D3DRENDERSTATE_FOGCOLOR];
    c->fogr = (fc >> 16) & 255; c->fogg = (fc >> 8) & 255; c->fogb = fc & 255;
    c->flat = rs[D3DRENDERSTATE_SHADEMODE] == D3DSHADE_FLAT;
    c->cull = rs[D3DRENDERSTATE_CULLMODE];
    return TRUE;
}

/* ---- vertex processing ---- */

static void color_from(DWORD col, float *r, float *g, float *b, float *a)
{
    *a = (float)(col >> 24); *r = (float)((col >> 16) & 255); *g = (float)((col >> 8) & 255); *b = (float)(col & 255);
}

static void xform(const D3DMATRIX *m, float x, float y, float z, float *o)
{
    o[0] = x * m->_11 + y * m->_21 + z * m->_31 + m->_41;
    o[1] = x * m->_12 + y * m->_22 + z * m->_32 + m->_42;
    o[2] = x * m->_13 + y * m->_23 + z * m->_33 + m->_43;
    o[3] = x * m->_14 + y * m->_24 + z * m->_34 + m->_44;
}

static float dot3(const float *a, const float *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
static void norm3(float *v) { float l = sqrtf(dot3(v, v)); if (l > 1e-12f) { v[0] /= l; v[1] /= l; v[2] /= l; } }

/* Direct3D 5 RGB lighting of an untransformed vertex, in world space. */
static void light_vertex(Device *d, const D3DVERTEX *in, V *o)
{
    Material *mat = material_from_handle(d->ls[D3DLIGHTSTATE_MATERIAL]);
    D3DMATERIAL def = { sizeof def, { 1, 1, 1, 1 } };
    const D3DMATERIAL *m = mat ? &mat->m : &def;
    DWORD amb = d->ls[D3DLIGHTSTATE_AMBIENT];
    float P[4], N[3] = {
        in->nx * d->world._11 + in->ny * d->world._21 + in->nz * d->world._31,
        in->nx * d->world._12 + in->ny * d->world._22 + in->nz * d->world._32,
        in->nx * d->world._13 + in->ny * d->world._23 + in->nz * d->world._33 };
    xform(&d->world, in->x, in->y, in->z, P);
    norm3(N);
    float dr = m->emissive.r + m->ambient.r * ((amb >> 16) & 255) / 255.0f;
    float dg = m->emissive.g + m->ambient.g * ((amb >> 8) & 255) / 255.0f;
    float db = m->emissive.b + m->ambient.b * (amb & 255) / 255.0f;
    float sr = 0, sg = 0, sb = 0;
    /* camera position from the view matrix (assumed rigid) */
    const D3DMATRIX *v = &d->view;
    float eye[3] = { -(v->_41 * v->_11 + v->_42 * v->_12 + v->_43 * v->_13),
                     -(v->_41 * v->_21 + v->_42 * v->_22 + v->_43 * v->_23),
                     -(v->_41 * v->_31 + v->_42 * v->_32 + v->_43 * v->_33) };
    Viewport *vp = d->current;
    for (int i = 0; vp && i < vp->nlights; i++) {
        const D3DLIGHT2 *l = &vp->lights[i]->l;
        if (!(l->dwFlags & D3DLIGHT_ACTIVE)) continue;
        float L[3], att = 1;
        if (l->dltType == D3DLIGHT_DIRECTIONAL) {
            L[0] = -l->dvDirection.x; L[1] = -l->dvDirection.y; L[2] = -l->dvDirection.z;
            norm3(L);
        } else {
            L[0] = l->dvPosition.x - P[0]; L[1] = l->dvPosition.y - P[1]; L[2] = l->dvPosition.z - P[2];
            float dist = sqrtf(dot3(L, L));
            norm3(L);
            if (l->dltType != D3DLIGHT_PARALLELPOINT) {
                if (l->dvRange > 0 && dist > l->dvRange) continue;
                /* Direct3D 5: intensity = a0 + a1*t + a2*t^2 with t = (range - distance) / range */
                float tt = l->dvRange > 0 ? (l->dvRange - dist) / l->dvRange : 1;
                float a0 = l->dvAttenuation0, a1 = l->dvAttenuation1, a2 = l->dvAttenuation2;
                att = (a0 == 0 && a1 == 0 && a2 == 0) ? 1 : a0 + a1 * tt + a2 * tt * tt;
                if (att <= 0) continue;
                if (l->dltType == D3DLIGHT_SPOT) {
                    float D[3] = { -l->dvDirection.x, -l->dvDirection.y, -l->dvDirection.z };
                    norm3(D);
                    float rho = dot3(L, D), ct = cosf(l->dvTheta * 0.5f), cp = cosf(l->dvPhi * 0.5f);
                    if (rho <= cp) continue;
                    if (rho < ct && ct > cp) att *= (rho - cp) / (ct - cp);
                }
            }
        }
        float ndl = dot3(N, L);
        if (ndl <= 0) continue;
        dr += m->diffuse.r * l->dcvColor.r * ndl * att;
        dg += m->diffuse.g * l->dcvColor.g * ndl * att;
        db += m->diffuse.b * l->dcvColor.b * ndl * att;
        if (m->power > 0 && !(l->dwFlags & D3DLIGHT_NO_SPECULAR)) {
            float V3[3] = { eye[0] - P[0], eye[1] - P[1], eye[2] - P[2] };
            norm3(V3);
            float H[3] = { L[0] + V3[0], L[1] + V3[1], L[2] + V3[2] };
            norm3(H);
            float s = dot3(N, H);
            if (s > 0) {
                s = powf(s, m->power) * att;
                sr += m->specular.r * l->dcvColor.r * s;
                sg += m->specular.g * l->dcvColor.g * s;
                sb += m->specular.b * l->dcvColor.b * s;
            }
        }
    }
    o->r = min(dr, 1.0f) * 255; o->g = min(dg, 1.0f) * 255; o->b = min(db, 1.0f) * 255;
    o->a = min(max(m->diffuse.a, 0.0f), 1.0f) * 255;
    o->sr = min(sr, 1.0f) * 255; o->sg = min(sg, 1.0f) * 255; o->sb = min(sb, 1.0f) * 255;
    o->fog = 1;
    if (d->ls[D3DLIGHTSTATE_FOGMODE] == D3DFOG_LINEAR) {
        float vz = P[0] * v->_13 + P[1] * v->_23 + P[2] * v->_33 + v->_43;
        float s = *(float *)&d->ls[D3DLIGHTSTATE_FOGSTART], e = *(float *)&d->ls[D3DLIGHTSTATE_FOGEND];
        if (e != s) o->fog = min(1.0f, max(0.0f, (e - vz) / (e - s)));
    }
}

static void project(const Ctx *c, V *v)
{
    float rhw = 1.0f / v->w;
    float nx = v->x * rhw, ny = v->y * rhw, nz = v->z * rhw;
    if (c->v2) {
        v->x = c->vx + c->vw * (nx - c->clipx) / c->clipw;
        v->y = c->vy + c->vh * (c->clipy - ny) / c->cliph;
        v->z = (nz - c->minz) / (c->maxz - c->minz);
    } else {
        v->x = c->vx + c->vw * 0.5f + c->scalex * nx;
        v->y = c->vy + c->vh * 0.5f - c->scaley * ny;
        v->z = nz;
    }
    v->w = rhw;
    if (c->k > 1) { /* pixel centers of the low-res picture -> centers of the matching k x k blocks */
        v->x = v->x * c->k + (c->k - 1) * 0.5f;
        v->y = v->y * c->k + (c->k - 1) * 0.5f;
    }
}

/* Clips a polygon against z >= minz*w, z <= maxz*w and w > eps; returns the new vertex count. */
static int clip_poly(const Ctx *c, V *in, int n, V *out)
{
    V buf[2][16];
    V *src = in;
    for (int plane = 0; plane < 3; plane++) {
        V *dst = plane == 2 ? out : buf[plane];
        int m = 0;
        for (int i = 0; i < n; i++) {
            const V *a = &src[i], *b = &src[(i + 1) % n];
            float da = plane == 0 ? a->z - c->minz * a->w : plane == 1 ? c->maxz * a->w - a->z : a->w - 1e-5f;
            float db = plane == 0 ? b->z - c->minz * b->w : plane == 1 ? c->maxz * b->w - b->z : b->w - 1e-5f;
            if (da >= 0) dst[m++] = *a;
            if ((da >= 0) != (db >= 0) && m < 15) {
                float t = da / (da - db);
                const float *fa = &a->x, *fb = &b->x;
                float *fo = &dst[m].x;
                for (int k = 0; k < NATTR - 2; k++) fo[k] = fa[k] + (fb[k] - fa[k]) * t;
                m++;
            }
        }
        n = m;
        src = dst;
        if (n < 3) return 0;
    }
    return n;
}

static void read_vertex(Device *d, D3DVERTEXTYPE vt, const BYTE *p, V *o, const D3DMATRIX *m)
{
    if (vt == D3DVT_TLVERTEX) {
        const D3DTLVERTEX *t = (const D3DTLVERTEX *)p;
        o->x = t->sx; o->y = t->sy; o->z = t->sz; o->w = t->rhw > 0 ? t->rhw : 1;
        color_from(t->color, &o->r, &o->g, &o->b, &o->a);
        float fa;
        color_from(t->specular, &o->sr, &o->sg, &o->sb, &fa);
        o->fog = fa / 255;
        o->u = t->tu; o->v = t->tv;
        return;
    }
    float cpos[4];
    if (vt == D3DVT_LVERTEX) {
        const D3DLVERTEX *l = (const D3DLVERTEX *)p;
        xform(m, l->x, l->y, l->z, cpos);
        color_from(l->color, &o->r, &o->g, &o->b, &o->a);
        float fa;
        color_from(l->specular, &o->sr, &o->sg, &o->sb, &fa);
        o->fog = fa / 255;
        o->u = l->tu; o->v = l->tv;
    } else {
        const D3DVERTEX *u = (const D3DVERTEX *)p;
        xform(m, u->x, u->y, u->z, cpos);
        light_vertex(d, u, o);
        o->u = u->tu; o->v = u->tv;
    }
    o->x = cpos[0]; o->y = cpos[1]; o->z = cpos[2]; o->w = cpos[3];
}

static int vsize(D3DVERTEXTYPE vt) { return vt == D3DVT_TLVERTEX ? sizeof(D3DTLVERTEX) : vt == D3DVT_LVERTEX ? sizeof(D3DLVERTEX) : sizeof(D3DVERTEX); }

static void triangle(Ctx *c, BOOL screen, V a, V b, V cc)
{
    if (screen) {
        draw_triangle(c, &a, &b, &cc);
        return;
    }
    V in[3] = { a, b, cc }, out[16];
    int n = clip_poly(c, in, 3, out);
    for (int i = 0; i < n; i++) project(c, &out[i]);
    for (int i = 1; i + 1 < n; i++) draw_triangle(c, &out[0], &out[i], &out[i + 1]);
}

static void line(const Ctx *c, BOOL screen, V a, V b)
{
    if (!screen) {
        if (a.w <= 1e-5f || b.w <= 1e-5f) return;
        project(c, &a);
        project(c, &b);
    }
    draw_line(c, &a, &b);
}

void raster_draw(Device *d, D3DPRIMITIVETYPE prim, D3DVERTEXTYPE vt, const void *verts, DWORD nverts,
                 const WORD *indices, DWORD nindices, DWORD flags)
{
    Ctx c;
    g_stat_draws++;
    if (!verts || !nverts || !setup(&c, d, TRUE)) return;
    D3DMATRIX m;
    matrix_multiply(&m, &d->world, &d->view);
    matrix_multiply(&m, &m, &d->proj);
    BOOL screen = vt == D3DVT_TLVERTEX;

    static V *vbuf;
    static DWORD vcap;
    if (nverts > vcap) {
        vcap = nverts + 256;
        vbuf = realloc(vbuf, vcap * sizeof *vbuf);
    }
    const BYTE *p = verts;
    int stride = vsize(vt);
    for (DWORD i = 0; i < nverts; i++) read_vertex(d, vt, p + i * stride, &vbuf[i], &m);
    if (screen && c.k > 1)
        for (DWORD i = 0; i < nverts; i++) {
            vbuf[i].x = vbuf[i].x * c.k + (c.k - 1) * 0.5f;
            vbuf[i].y = vbuf[i].y * c.k + (c.k - 1) * 0.5f;
        }

    DWORD n = indices ? nindices : nverts;
#define IDX(i) (indices ? (DWORD)indices[i] : (DWORD)(i))
#define VX(i) (IDX(i) < nverts ? vbuf[IDX(i)] : vbuf[0])
    switch (prim) {
    case D3DPT_TRIANGLELIST:
        for (DWORD i = 0; i + 2 < n; i += 3) triangle(&c, screen, VX(i), VX(i + 1), VX(i + 2));
        break;
    case D3DPT_TRIANGLESTRIP:
        for (DWORD i = 0; i + 2 < n; i++)
            if (i & 1) triangle(&c, screen, VX(i + 1), VX(i), VX(i + 2));
            else triangle(&c, screen, VX(i), VX(i + 1), VX(i + 2));
        break;
    case D3DPT_TRIANGLEFAN:
        for (DWORD i = 1; i + 1 < n; i++) triangle(&c, screen, VX(0), VX(i), VX(i + 1));
        break;
    case D3DPT_LINELIST:
        for (DWORD i = 0; i + 1 < n; i += 2) line(&c, screen, VX(i), VX(i + 1));
        break;
    case D3DPT_LINESTRIP:
        for (DWORD i = 0; i + 1 < n; i++) line(&c, screen, VX(i), VX(i + 1));
        break;
    case D3DPT_POINTLIST:
        for (DWORD i = 0; i < n; i++) {
            V v = VX(i);
            if (!screen) { if (v.w <= 1e-5f) continue; project(&c, &v); }
            draw_point(&c, &v);
        }
        break;
    default:
        log_once("primitive type %d not supported", prim);
    }
#undef VX
#undef IDX
    if (gq.on) {
        GpuState st = { c.rt, c.tex, c.keyed != NULL, c.bilinear, c.addru, c.addrv, c.tblend, c.tex_alpha, c.zenable,
                        c.zwrite, c.zfunc, c.blend, c.srcb, c.dstb, c.atest, c.afunc, c.aref, c.spec, c.fog, c.flat,
                        c.dev->rs[D3DRENDERSTATE_FOGCOLOR], { c.cx0, c.cy0, c.cx1, c.cy1 } };
        int topology = prim == D3DPT_POINTLIST ? GPU_POINTS : prim == D3DPT_LINELIST || prim == D3DPT_LINESTRIP ? GPU_LINES : GPU_TRIANGLES;
        gpu_draw(&st, topology, &gq.v[0].x, gq.n);
        gq.n = 0;
        gq.on = FALSE;
        c.rt->version++;
    }
}

void raster_clear(Device *d, DWORD count, const D3DRECT *rects, DWORD flags)
{
    raster_flush();
    Surface *rt = d->target;
    if (!rt) return;
    Viewport *vp = d->current;
    WORD color = 0;
    if (vp) {
        Material *m = material_from_handle(vp->background);
        if (m) color = rgb_to_565((DWORD)(min(max(m->m.diffuse.r, 0.0f), 1.0f) * 255), (DWORD)(min(max(m->m.diffuse.g, 0.0f), 1.0f) * 255),
                                  (DWORD)(min(max(m->m.diffuse.b, 0.0f), 1.0f) * 255));
    }
    D3DRECT whole = { 0, 0, rt->w, rt->h };
    if (!count || !rects) { count = 1; rects = &whole; }
    if (g_gpu && rt->bpp == 16 && (rt->caps & DDSCAPS_3DDEVICE)) {
        gpu_clear(rt, count, rects, flags, color);
        if (g_gpu) {
            rt->version++;
            return;
        }
    }
    int k = rt->bpp == 16 ? surface_hires(rt) : 1;
    BYTE *bits = k > 1 ? (BYTE *)rt->buf.hi : rt->buf.bits;
    int pitch = k > 1 ? rt->w * k * 2 : rt->pitch;
    Surface *zs = rt->zbuffer;
    WORD *zb = NULL;
    int zpitch = 0, zw = 0, zh = 0;
    if (zs && zs->zbits) {
        zb = k > 1 ? surface_hires_z(zs, k) : zs->zbits;
        zpitch = k > 1 ? zs->w * k : zs->pitch / 2;
        zw = zs->w * k;
        zh = zs->h * k;
    }
    for (DWORD i = 0; i < count; i++) {
        int x0 = max(0, rects[i].x1) * k, y0 = max(0, rects[i].y1) * k;
        int x1 = min(rt->w, rects[i].x2) * k, y1 = min(rt->h, rects[i].y2) * k;
        for (int y = y0; y < y1; y++) {
            if ((flags & D3DCLEAR_TARGET) && rt->bpp == 16) {
                WORD *p = (WORD *)(bits + y * pitch);
                for (int x = x0; x < x1; x++) p[x] = color;
            }
            if ((flags & D3DCLEAR_ZBUFFER) && zb && y < zh) {
                WORD *z = zb + y * zpitch;
                for (int x = x0; x < min(x1, zw); x++) z[x] = 0xFFFF;
            }
        }
    }
    rt->version++;
}

HRESULT raster_transform_vertices(Viewport *vp, DWORD n, D3DTRANSFORMDATA *td, DWORD flags, DWORD *offscreen)
{
    Device *d = vp->dev;
    if (!d) return D3DERR_VIEWPORTHASNODEVICE;
    Ctx c;
    Viewport *saved = d->current;
    d->current = vp;
    BOOL ok = setup(&c, d, FALSE);
    d->current = saved;
    if (!ok) return DDERR_GENERIC;
    D3DMATRIX m;
    matrix_multiply(&m, &d->world, &d->view);
    matrix_multiply(&m, &m, &d->proj);
    DWORD inter = ~0u, uni = 0;
    D3DRECT ext = { LONG_MAX, LONG_MAX, LONG_MIN, LONG_MIN };
    for (DWORD i = 0; i < n; i++) {
        const float *in = (const float *)((const BYTE *)td->lpIn + i * td->dwInSize);
        float o[4];
        xform(&m, in[0], in[1], in[2], o);
        DWORD code = 0;
        if (o[3] > 0) {
            float nx = o[0] / o[3], ny = o[1] / o[3];
            if (c.v2) {
                if (nx < c.clipx) code |= D3DCLIP_LEFT;
                if (nx > c.clipx + c.clipw) code |= D3DCLIP_RIGHT;
                if (ny > c.clipy) code |= D3DCLIP_TOP;
                if (ny < c.clipy - c.cliph) code |= D3DCLIP_BOTTOM;
            } else {
                if (nx < -vp->v1.dvMaxX) code |= D3DCLIP_LEFT;
                if (nx > vp->v1.dvMaxX) code |= D3DCLIP_RIGHT;
                if (ny > vp->v1.dvMaxY) code |= D3DCLIP_TOP;
                if (ny < -vp->v1.dvMaxY) code |= D3DCLIP_BOTTOM;
            }
        }
        if (o[2] < c.minz * o[3] || o[3] <= 0) code |= D3DCLIP_FRONT;
        if (o[2] > c.maxz * o[3]) code |= D3DCLIP_BACK;
        inter &= code;
        uni |= code;
        V v = { o[0], o[1], o[2], o[3] };
        if (o[3] > 1e-6f) project(&c, &v);
        float *out = (float *)((BYTE *)td->lpOut + i * td->dwOutSize);
        out[0] = v.x; out[1] = v.y; out[2] = v.z; out[3] = v.w;
        if (td->lpHOut) {
            D3DHVERTEX *h = &((D3DHVERTEX *)td->lpHOut)[i];
            h->dwFlags = code;
            h->hx = o[0]; h->hy = o[1]; h->hz = o[2];
        }
        if (!code) {
            ext.x1 = min(ext.x1, (LONG)v.x); ext.y1 = min(ext.y1, (LONG)v.y);
            ext.x2 = max(ext.x2, (LONG)v.x); ext.y2 = max(ext.y2, (LONG)v.y);
        }
    }
    td->dwClipIntersection = n ? inter : 0;
    td->dwClipUnion = uni;
    if (ext.x1 <= ext.x2) td->drExtent = ext;
    if (offscreen) *offscreen = n ? inter : 0;
    return D3D_OK;
}
