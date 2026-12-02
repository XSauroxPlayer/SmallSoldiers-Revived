/* Direct3D 11 back end (see gpu.h). The 3D of a target is drawn into a GPU texture at the render scale; the CPU
   copies (bits, hi) are refreshed only when the game touches the pixels itself (Lock, Blt, GetDC). */
#define COBJMACROS
#include "gpu.h"
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#include <stdlib.h>

BOOL g_gpu = TRUE;

typedef struct { ID3D11Texture2D *tex; ID3D11RenderTargetView *rtv; ID3D11ShaderResourceView *srv; int w, h; } Target;
typedef struct { ID3D11Texture2D *tex; ID3D11DepthStencilView *dsv; int w, h; } Depth;
/* [0] as decoded, [1] with the color key: alpha 0 on keyed texels, their color taken from a neighbor so
   filtering does not bleed the key color */
typedef struct { ID3D11Texture2D *tex[2]; ID3D11ShaderResourceView *srv[2]; DWORD ver[2], palver[2]; BOOL valid[2]; } Tex;

typedef struct {
    float target_w, target_h;
    int has_tex, tblend;
    int tex_alpha, colorkey, atest, afunc;
    float aref;
    int fog, spec, flat;
    float fog_color[4];
    float src_w, src_h;                 /* presentation: the picture's size and the taps per side to average */
    int taps, pad;
} Consts;

static ID3D11Device *dev;
static ID3D11DeviceContext *ctx;
static ID3D11DeviceContext1 *ctx1;
static IDXGIFactory2 *factory;
static IDXGISwapChain1 *swap;
static ID3D11RenderTargetView *swap_rtv;
static HWND swap_hwnd;
static int swap_w, swap_h;
static ID3D11VertexShader *vs_3d, *vs_quad;
static ID3D11PixelShader *ps_3d, *ps_copy, *ps_overlay;
static ID3D11InputLayout *layout;
static ID3D11Buffer *cbuf, *vbuf;
static UINT vbuf_size;
static ID3D11RasterizerState *raster_state;
static ID3D11BlendState *blend_overlay, *blend_none;
static ID3D11DepthStencilState *depth_off;
static Target frame;                    /* CPU pictures on their way to the screen */
static BOOL failed;

static const char shader_src[] =
    "cbuffer State : register(b0) {\n"
    "    float2 target_size; int has_tex; int tblend;\n"
    "    int tex_alpha; int colorkey; int atest; int afunc;\n"
    "    float aref; int fog; int spec; int flat;\n"
    "    float4 fog_color;\n"
    "    float2 src_size; int taps; int pad;\n"
    "};\n"
    "Texture2D tex : register(t0);\n"
    "SamplerState smp : register(s0);\n"
    "SamplerState smp_point : register(s1);\n"
    "struct VIn { float4 pos : POSITION; float4 col : COLOR0; float4 spc : COLOR1; float2 uv : TEXCOORD0; };\n"
    "struct PIn {\n"
    "    float4 pos : SV_Position;\n"
    "    float4 col : COLOR0; nointerpolation float4 colf : COLOR2;\n"
    "    float4 spc : COLOR1; nointerpolation float4 spcf : COLOR3;\n"
    "    float2 uv : TEXCOORD0;\n"
    "};\n"
    "PIn vs3d(VIn v) {\n"
    "    PIn o;\n"
    "    float w = 1.0 / max(v.pos.w, 1e-20);\n"
    "    float2 ndc = float2((v.pos.x + 0.5) / target_size.x * 2 - 1, 1 - (v.pos.y + 0.5) / target_size.y * 2);\n"
    "    o.pos = float4(ndc * w, v.pos.z * w, w);\n"
    "    o.col = v.col / 255; o.colf = o.col;\n"
    "    o.spc = float4(v.spc.rgb / 255, v.spc.a); o.spcf = o.spc;\n"
    "    o.uv = v.uv;\n"
    "    return o;\n"
    "}\n"
    "bool cmp(int f, float a, float b) {\n"
    "    if (f == 1) return false; if (f == 2) return a < b; if (f == 3) return a == b; if (f == 4) return a <= b;\n"
    "    if (f == 5) return a > b; if (f == 6) return a != b; if (f == 7) return a >= b; return true;\n"
    "}\n"
    "float4 ps3d(PIn i) : SV_Target {\n"
    "    float4 c = saturate(flat ? i.colf : i.col);\n"
    "    float3 s = saturate(flat ? i.spcf.rgb : i.spc.rgb);\n"
    "    if (has_tex) {\n"
    "        float4 t = tex.Sample(smp, i.uv);\n"
    "        if (colorkey && tex.Sample(smp_point, i.uv).a == 0) discard;\n"
    "        if (!tex_alpha) t.a = 1;\n"
    "        if (tblend == 1 || tblend == 5 || tblend == 7) c = t;\n"
    "        else if (tblend == 3) c.rgb = lerp(c.rgb, t.rgb, t.a);\n"
    "        else if (tblend == 4) c *= t;\n"
    "        else if (tblend == 8) c.rgb = saturate(c.rgb + t.rgb);\n"
    "        else { c.rgb *= t.rgb; if (tex_alpha) c.a = t.a; }\n"
    "    }\n"
    "    if (spec) c.rgb = saturate(c.rgb + s);\n"
    "    if (fog) c.rgb = lerp(fog_color.rgb, c.rgb, saturate(i.spc.a));\n"
    "    if (atest && !cmp(afunc, floor(c.a * 255 + 0.5), aref)) discard;\n"
    "    return c;\n"
    "}\n"
    "struct QOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "QOut vsquad(uint id : SV_VertexID) {\n"
    "    QOut o;\n"
    "    float2 p = float2(id & 1, id >> 1);\n"
    "    o.pos = float4(p.x * 2 - 1, 1 - p.y * 2, 0, 1);\n"
    "    o.uv = p;\n"
    "    return o;\n"
    "}\n"
    /* shrinking by n: the average of the n x n source pixels under each screen pixel (supersampling) */
    "float4 pscopy(QOut i) : SV_Target {\n"
    "    if (taps <= 1) return float4(tex.Sample(smp, i.uv).rgb, 1);\n"
    "    float2 texel = 1 / src_size, base = i.uv - texel * (taps - 1) * 0.5;\n"
    "    float3 sum = 0;\n"
    "    for (int y = 0; y < taps; y++)\n"
    "        for (int x = 0; x < taps; x++) sum += tex.SampleLevel(smp_point, base + texel * float2(x, y), 0).rgb;\n"
    "    return float4(sum / (taps * taps), 1);\n"
    "}\n"
    /* the text layer: GDI leaves alpha 0 where it drew, the rest stays at 1 */
    "float4 psoverlay(QOut i) : SV_Target { float4 t = tex.Sample(smp_point, i.uv); return float4(t.rgb, 1 - t.a); }\n";

static ID3DBlob *compile(pD3DCompile fn, const char *entry, const char *profile)
{
    ID3DBlob *code = NULL, *err = NULL;
    HRESULT hr = fn(shader_src, sizeof shader_src - 1, "gpu.hlsl", NULL, NULL, entry, profile,
                    D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
    if (FAILED(hr)) log_line("GPU: shader %s does not compile: %s", entry, err ? (char *)ID3D10Blob_GetBufferPointer(err) : "?");
    if (err) ID3D10Blob_Release(err);
    return SUCCEEDED(hr) ? code : NULL;
}

static BOOL create_shaders(void)
{
    HMODULE m = LoadLibraryA("d3dcompiler_47.dll");
    pD3DCompile fn = m ? (pD3DCompile)(void *)GetProcAddress(m, "D3DCompile") : NULL;
    if (!fn) {
        log_line("GPU: d3dcompiler_47.dll not available");
        return FALSE;
    }
    ID3DBlob *b[5] = { compile(fn, "vs3d", "vs_4_0"), compile(fn, "ps3d", "ps_4_0"), compile(fn, "vsquad", "vs_4_0"),
                       compile(fn, "pscopy", "ps_4_0"), compile(fn, "psoverlay", "ps_4_0") };
    BOOL ok = b[0] && b[1] && b[2] && b[3] && b[4];
    if (ok) {
        const void *p[5];
        SIZE_T n[5];
        for (int i = 0; i < 5; i++) p[i] = ID3D10Blob_GetBufferPointer(b[i]), n[i] = ID3D10Blob_GetBufferSize(b[i]);
        ok = SUCCEEDED(ID3D11Device_CreateVertexShader(dev, p[0], n[0], NULL, &vs_3d)) &&
             SUCCEEDED(ID3D11Device_CreatePixelShader(dev, p[1], n[1], NULL, &ps_3d)) &&
             SUCCEEDED(ID3D11Device_CreateVertexShader(dev, p[2], n[2], NULL, &vs_quad)) &&
             SUCCEEDED(ID3D11Device_CreatePixelShader(dev, p[3], n[3], NULL, &ps_copy)) &&
             SUCCEEDED(ID3D11Device_CreatePixelShader(dev, p[4], n[4], NULL, &ps_overlay));
        D3D11_INPUT_ELEMENT_DESC el[] = {
            { "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "COLOR", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 32, D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 48, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        };
        ok = ok && SUCCEEDED(ID3D11Device_CreateInputLayout(dev, el, ARRAYSIZE(el), p[0], n[0], &layout));
    }
    for (int i = 0; i < 5; i++) if (b[i]) ID3D10Blob_Release(b[i]);
    return ok;
}

static BOOL create_states(void)
{
    D3D11_BUFFER_DESC bd = { sizeof(Consts), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE };
    D3D11_RASTERIZER_DESC rd = { D3D11_FILL_SOLID, D3D11_CULL_NONE, FALSE, 0, 0, 0, FALSE, TRUE, FALSE, FALSE };
    D3D11_DEPTH_STENCIL_DESC dd = { FALSE, D3D11_DEPTH_WRITE_MASK_ZERO, D3D11_COMPARISON_ALWAYS };
    D3D11_BLEND_DESC bo = { 0 }, bn = { 0 };
    bo.RenderTarget[0] = (D3D11_RENDER_TARGET_BLEND_DESC){ TRUE, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD,
                                                           D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, 7 };
    bn.RenderTarget[0] = (D3D11_RENDER_TARGET_BLEND_DESC){ FALSE, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD,
                                                           D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, 15 };
    return SUCCEEDED(ID3D11Device_CreateBuffer(dev, &bd, NULL, &cbuf)) &&
           SUCCEEDED(ID3D11Device_CreateRasterizerState(dev, &rd, &raster_state)) &&
           SUCCEEDED(ID3D11Device_CreateDepthStencilState(dev, &dd, &depth_off)) &&
           SUCCEEDED(ID3D11Device_CreateBlendState(dev, &bo, &blend_overlay)) &&
           SUCCEEDED(ID3D11Device_CreateBlendState(dev, &bn, &blend_none));
}

static BOOL start(void)
{
    if (dev) return TRUE;
    if (failed || !g_gpu) return FALSE;
    failed = TRUE;
    D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 }, got;
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
                                   ARRAYSIZE(levels), D3D11_SDK_VERSION, &dev, &got, &ctx);
    if (hr == E_INVALIDARG) /* runtimes without 11.1 */
        hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels + 1,
                               ARRAYSIZE(levels) - 1, D3D11_SDK_VERSION, &dev, &got, &ctx);
    if (FAILED(hr)) {
        log_line("GPU: no Direct3D 11 device (0x%08lx): drawing on the CPU", (unsigned long)hr);
        g_gpu = FALSE;
        return FALSE;
    }
    ID3D11DeviceContext_QueryInterface(ctx, &IID_ID3D11DeviceContext1, (void **)&ctx1);
    IDXGIDevice *dxdev = NULL;
    IDXGIAdapter *adapter = NULL;
    DXGI_ADAPTER_DESC ad = { 0 };
    if (SUCCEEDED(ID3D11Device_QueryInterface(dev, &IID_IDXGIDevice, (void **)&dxdev)) &&
        SUCCEEDED(IDXGIDevice_GetAdapter(dxdev, &adapter))) {
        IDXGIAdapter_GetDesc(adapter, &ad);
        IDXGIAdapter_GetParent(adapter, &IID_IDXGIFactory2, (void **)&factory);
    }
    if (adapter) IDXGIAdapter_Release(adapter);
    if (dxdev) IDXGIDevice_Release(dxdev);
    if (!factory || !create_shaders() || !create_states()) {
        log_line("GPU: setup failed: drawing on the CPU");
        g_gpu = FALSE;
        return FALSE;
    }
    log_line("GPU: %ls, feature level %x", ad.Description, got);
    failed = FALSE;
    return TRUE;
}

BOOL gpu_ready(HWND hwnd) { return start(); }

/* ---- pixels between CPU and GPU ---- */

static inline DWORD from_565(WORD p)
{
    DWORD r = p >> 11, g = (p >> 5) & 63, b = p & 31;
    return 0xFF000000 | (r << 3 | r >> 2) << 16 | (g << 2 | g >> 4) << 8 | (b << 3 | b >> 2);
}
static inline WORD to_565(DWORD c) { return (WORD)(((c >> 19) & 31) << 11 | ((c >> 10) & 63) << 5 | ((c >> 3) & 31)); }

/* the current CPU picture of s, enlarged k times, as BGRA rows of w*k pixels */
static DWORD *cpu_picture(Surface *s, int k)
{
    int w = s->w * k, h = s->h * k;
    DWORD *out = malloc((size_t)w * h * 4);
    if (!out) return NULL;
    const Buffer *b = &s->buf;
    if (b->hi_live && b->hi_k == k) {
        for (size_t i = 0; i < (size_t)w * h; i++) out[i] = from_565(b->hi[i]);
    } else {
        for (int y = 0; y < h; y++) {
            const WORD *src = (const WORD *)(b->bits + (y / k) * s->pitch);
            for (int x = 0; x < w; x++) out[(size_t)y * w + x] = from_565(src[x / k]);
        }
    }
    return out;
}

static BOOL create_target(Target *t, int w, int h, BOOL rt)
{
    D3D11_TEXTURE2D_DESC td = { w, h, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT,
                                D3D11_BIND_SHADER_RESOURCE | (rt ? D3D11_BIND_RENDER_TARGET : 0) };
    memset(t, 0, sizeof *t);
    if (FAILED(ID3D11Device_CreateTexture2D(dev, &td, NULL, &t->tex))) return FALSE;
    ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)t->tex, NULL, &t->srv);
    if (rt) ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)t->tex, NULL, &t->rtv);
    t->w = w;
    t->h = h;
    return t->srv && (!rt || t->rtv);
}

static void free_target(Target *t)
{
    if (t->rtv) ID3D11RenderTargetView_Release(t->rtv);
    if (t->srv) ID3D11ShaderResourceView_Release(t->srv);
    if (t->tex) ID3D11Texture2D_Release(t->tex);
    memset(t, 0, sizeof *t);
}

static Target *target_of(Surface *s, int k)
{
    Buffer *b = &s->buf;
    Target *t = b->gpu;
    if (t && (t->w != s->w * k || t->h != s->h * k)) {
        gpu_free_buffer(b);
        t = NULL;
    }
    if (!t) {
        t = calloc(1, sizeof *t);
        if (!t || !create_target(t, s->w * k, s->h * k, TRUE)) {
            if (t) free_target(t);
            free(t);
            log_line("GPU: no %dx%d render target", s->w * k, s->h * k);
            return NULL;
        }
        b->gpu = t;
        b->gpu_live = FALSE;
    }
    return t;
}

int gpu_target_begin(Surface *rt)
{
    if (!start()) return 0;
    int k = max(1, g_render_scale);
    Target *t = target_of(rt, k);
    if (!t) return 0;
    if (!rt->buf.gpu_live) {
        DWORD *px = cpu_picture(rt, k);
        if (px) ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)t->tex, 0, NULL, px, t->w * 4, 0);
        free(px);
        rt->buf.gpu_live = TRUE;
        rt->buf.hi_live = FALSE;
    }
    return k;
}

/* reads a texture back as BGRA rows; the caller frees */
static DWORD *read_texture(ID3D11Texture2D *tex, int w, int h)
{
    D3D11_TEXTURE2D_DESC td = { w, h, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, { 1, 0 }, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ };
    ID3D11Texture2D *staging;
    if (FAILED(ID3D11Device_CreateTexture2D(dev, &td, NULL, &staging))) return NULL;
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)staging, (ID3D11Resource *)tex);
    DWORD *out = NULL;
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &m))) {
        out = malloc((size_t)w * h * 4);
        if (out)
            for (int y = 0; y < h; y++) memcpy(out + (size_t)y * w, (BYTE *)m.pData + (size_t)y * m.RowPitch, w * 4);
        ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)staging, 0);
    }
    ID3D11Texture2D_Release(staging);
    return out;
}

void gpu_to_cpu(Surface *s)
{
    Buffer *b = &s->buf;
    Target *t = b->gpu;
    if (!b->gpu_live || !t) return;
    b->gpu_live = FALSE;
    DWORD *px = read_texture(t->tex, t->w, t->h);
    if (!px) {
        log_line("GPU: reading a %dx%d picture back failed", t->w, t->h);
        return;
    }
    int k = t->w / s->w;
    if (k > 1 && surface_hires(s) == k) { /* the picture stays at the high resolution, in hi */
        for (size_t i = 0; i < (size_t)t->w * t->h; i++) b->hi[i] = to_565(px[i]);
        b->hi_live = TRUE;
    } else { /* low resolution: the top-left pixel of each k x k block */
        b->hi_live = FALSE;
        for (int y = 0; y < s->h; y++) {
            WORD *dst = (WORD *)(b->bits + y * s->pitch);
            const DWORD *src = px + (size_t)y * k * t->w;
            for (int x = 0; x < s->w; x++) dst[x] = to_565(src[x * k]);
        }
    }
    free(px);
}

/* ---- depth ---- */

static Depth *depth_of(Surface *z, int w, int h)
{
    Depth *d = z->gpu_depth;
    if (d && (d->w != w || d->h != h)) {
        gpu_free_surface(z);
        d = NULL;
    }
    if (d) return d;
    d = calloc(1, sizeof *d);
    D3D11_TEXTURE2D_DESC td = { w, h, 1, 1, DXGI_FORMAT_D32_FLOAT, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_DEPTH_STENCIL };
    if (!d || FAILED(ID3D11Device_CreateTexture2D(dev, &td, NULL, &d->tex)) ||
        FAILED(ID3D11Device_CreateDepthStencilView(dev, (ID3D11Resource *)d->tex, NULL, &d->dsv))) {
        if (d && d->tex) ID3D11Texture2D_Release(d->tex);
        free(d);
        log_line("GPU: no %dx%d depth buffer", w, h);
        return NULL;
    }
    d->w = w;
    d->h = h;
    ID3D11DeviceContext_ClearDepthStencilView(ctx, d->dsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
    z->gpu_depth = d;
    return d;
}

void gpu_clear_depth(Surface *z)
{
    Depth *d = z->gpu_depth;
    if (d) ID3D11DeviceContext_ClearDepthStencilView(ctx, d->dsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
}

/* ---- textures ---- */

static ID3D11ShaderResourceView *texture_view(Surface *s, BOOL keyed)
{
    Tex *g = s->gpu_tex;
    if (!g) g = s->gpu_tex = calloc(1, sizeof *g);
    if (!g) return NULL;
    int i = keyed ? 1 : 0;
    if (g->valid[i] && g->ver[i] == s->tex_version && g->palver[i] == s->tex_pal_version) return g->srv[i];
    if (!g->tex[i]) {
        D3D11_TEXTURE2D_DESC td = { s->w, s->h, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE };
        if (FAILED(ID3D11Device_CreateTexture2D(dev, &td, NULL, &g->tex[i]))) return NULL;
        ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)g->tex[i], NULL, &g->srv[i]);
    }
    const DWORD *px = s->tex_argb;
    DWORD *keyed_px = NULL;
    if (keyed) {
        int w = s->w, h = s->h;
        keyed_px = malloc((size_t)w * h * 4);
        if (!keyed_px) return NULL;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                int j = y * w + x;
                DWORD c = s->tex_argb[j];
                if (s->tex_keyed[j]) { /* a neighbor's color, alpha 0 */
                    static const int dx[4] = { -1, 1, 0, 0 }, dy[4] = { 0, 0, -1, 1 };
                    c = 0;
                    for (int n = 0; n < 4; n++) {
                        int nx = (x + dx[n] + w) % w, ny = (y + dy[n] + h) % h;
                        if (!s->tex_keyed[ny * w + nx]) { c = s->tex_argb[ny * w + nx] & 0xFFFFFF; break; }
                    }
                }
                keyed_px[j] = c;
            }
        px = keyed_px;
    }
    ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)g->tex[i], 0, NULL, px, s->w * 4, 0);
    free(keyed_px);
    g->ver[i] = s->tex_version;
    g->palver[i] = s->tex_pal_version;
    g->valid[i] = TRUE;
    return g->srv[i];
}

/* ---- state objects, made once per combination ---- */

static ID3D11BlendState *blend_state(BOOL on, int src, int dst)
{
    static struct { DWORD key; ID3D11BlendState *s; } cache[64];
    static int n;
    if (src == D3DBLEND_BOTHSRCALPHA) src = D3DBLEND_SRCALPHA, dst = D3DBLEND_INVSRCALPHA;
    if (src == D3DBLEND_BOTHINVSRCALPHA) src = D3DBLEND_INVSRCALPHA, dst = D3DBLEND_SRCALPHA;
    if (src < 1 || src > 11) src = D3DBLEND_ONE;
    if (dst < 1 || dst > 11) dst = D3DBLEND_ZERO;
    DWORD key = on ? 0x10000 | src | dst << 8 : 0;
    for (int i = 0; i < n; i++) if (cache[i].key == key) return cache[i].s;
    /* Direct3D 5 and 11 number the blend factors ZERO..SRCALPHASAT the same way. The target's alpha stays at 1
       (it is never written), as Direct3D 5 targets without alpha read. */
    D3D11_BLEND_DESC d = { 0 };
    d.RenderTarget[0] = (D3D11_RENDER_TARGET_BLEND_DESC){ on, (D3D11_BLEND)src, (D3D11_BLEND)dst, D3D11_BLEND_OP_ADD,
                                                          D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, 7 };
    ID3D11BlendState *s = NULL;
    ID3D11Device_CreateBlendState(dev, &d, &s);
    if (n < ARRAYSIZE(cache)) cache[n].key = key, cache[n++].s = s;
    return s;
}

static ID3D11DepthStencilState *depth_state(BOOL on, BOOL write, int func)
{
    static struct { DWORD key; ID3D11DepthStencilState *s; } cache[32];
    static int n;
    if (func < 1 || func > 8) func = D3DCMP_LESSEQUAL;
    if (!on) return depth_off;
    DWORD key = 1 | write << 1 | func << 2;
    for (int i = 0; i < n; i++) if (cache[i].key == key) return cache[i].s;
    D3D11_DEPTH_STENCIL_DESC d = { TRUE, write ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO, (D3D11_COMPARISON_FUNC)func };
    ID3D11DepthStencilState *s = NULL;
    ID3D11Device_CreateDepthStencilState(dev, &d, &s);
    if (n < ARRAYSIZE(cache)) cache[n].key = key, cache[n++].s = s;
    return s;
}

static ID3D11SamplerState *sampler(BOOL linear, int addru, int addrv)
{
    static struct { DWORD key; ID3D11SamplerState *s; } cache[32];
    static int n;
    if (addru < 1 || addru > 4) addru = D3DTADDRESS_WRAP; /* the same numbers in Direct3D 11 */
    if (addrv < 1 || addrv > 4) addrv = D3DTADDRESS_WRAP;
    DWORD key = linear | addru << 1 | addrv << 4;
    for (int i = 0; i < n; i++) if (cache[i].key == key) return cache[i].s;
    D3D11_SAMPLER_DESC d = { linear ? D3D11_FILTER_MIN_MAG_MIP_LINEAR : D3D11_FILTER_MIN_MAG_MIP_POINT,
                             (D3D11_TEXTURE_ADDRESS_MODE)addru, (D3D11_TEXTURE_ADDRESS_MODE)addrv, D3D11_TEXTURE_ADDRESS_WRAP,
                             0, 1, D3D11_COMPARISON_NEVER, { 0, 0, 0, 0 }, 0, D3D11_FLOAT32_MAX };
    ID3D11SamplerState *s = NULL;
    ID3D11Device_CreateSamplerState(dev, &d, &s);
    if (n < ARRAYSIZE(cache)) cache[n].key = key, cache[n++].s = s;
    return s;
}

static void set_consts(const Consts *c)
{
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)cbuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        memcpy(m.pData, c, sizeof *c);
        ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)cbuf, 0);
    }
    ID3D11DeviceContext_VSSetConstantBuffers(ctx, 0, 1, &cbuf);
    ID3D11DeviceContext_PSSetConstantBuffers(ctx, 0, 1, &cbuf);
}

static void set_target(ID3D11RenderTargetView *rtv, ID3D11DepthStencilView *dsv, int w, int h)
{
    ID3D11ShaderResourceView *none = NULL;
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &none);
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, dsv);
    D3D11_VIEWPORT vp = { 0, 0, (float)w, (float)h, 0, 1 };
    ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
    ID3D11DeviceContext_RSSetState(ctx, raster_state);
}

/* ---- drawing ---- */

void gpu_draw(const GpuState *st, int topology, const float *verts, int nverts)
{
    Target *t = st->rt->buf.gpu;
    if (!dev || !t || nverts <= 0) return;
    UINT bytes = nverts * GPU_VERTEX_FLOATS * 4;
    if (bytes > vbuf_size) {
        if (vbuf) ID3D11Buffer_Release(vbuf);
        vbuf = NULL;
        vbuf_size = max(bytes, 256 * 1024);
        D3D11_BUFFER_DESC bd = { vbuf_size, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE };
        if (FAILED(ID3D11Device_CreateBuffer(dev, &bd, NULL, &vbuf))) {
            vbuf_size = 0;
            return;
        }
    }
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)vbuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
    memcpy(m.pData, verts, bytes);
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)vbuf, 0);

    Surface *z = st->rt->zbuffer;
    Depth *d = z && z->zbits ? depth_of(z, t->w, t->h) : NULL;
    set_target(t->rtv, d ? d->dsv : NULL, t->w, t->h);
    D3D11_RECT sc = { st->scissor.left, st->scissor.top, st->scissor.right, st->scissor.bottom };
    ID3D11DeviceContext_RSSetScissorRects(ctx, 1, &sc);

    Consts c = { (float)t->w, (float)t->h };
    ID3D11ShaderResourceView *srv = NULL;
    if (st->tex && st->tex->tex_argb) {
        BOOL keyed = st->colorkey && st->tex->tex_keyed;
        srv = texture_view(st->tex, keyed);
        c.has_tex = srv != NULL;
        c.colorkey = keyed;
    }
    c.tblend = st->tblend;
    c.tex_alpha = st->tex_alpha;
    c.atest = st->atest;
    c.afunc = st->afunc;
    c.aref = (float)st->aref;
    c.fog = st->fog;
    c.spec = st->spec;
    c.flat = st->flat;
    c.fog_color[0] = ((st->fog_color >> 16) & 255) / 255.0f;
    c.fog_color[1] = ((st->fog_color >> 8) & 255) / 255.0f;
    c.fog_color[2] = (st->fog_color & 255) / 255.0f;
    set_consts(&c);

    ID3D11SamplerState *smp[2] = { sampler(st->bilinear, st->addru, st->addrv), sampler(FALSE, st->addru, st->addrv) };
    ID3D11DeviceContext_PSSetSamplers(ctx, 0, 2, smp);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &srv);
    ID3D11DeviceContext_OMSetBlendState(ctx, blend_state(st->blend, st->srcb, st->dstb), NULL, 0xFFFFFFFF);
    ID3D11DeviceContext_OMSetDepthStencilState(ctx, d ? depth_state(st->zenable, st->zwrite, st->zfunc) : depth_off, 0);
    UINT stride = GPU_VERTEX_FLOATS * 4, offset = 0;
    ID3D11DeviceContext_IASetInputLayout(ctx, layout);
    ID3D11DeviceContext_IASetVertexBuffers(ctx, 0, 1, &vbuf, &stride, &offset);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx, (D3D11_PRIMITIVE_TOPOLOGY)topology);
    ID3D11DeviceContext_VSSetShader(ctx, vs_3d, NULL, 0);
    ID3D11DeviceContext_PSSetShader(ctx, ps_3d, NULL, 0);
    ID3D11DeviceContext_Draw(ctx, nverts, 0);
}

void gpu_clear(Surface *rt, DWORD count, const D3DRECT *rects, DWORD flags, WORD color)
{
    if (!start()) return;
    BOOL whole = count == 1 && rects[0].x1 <= 0 && rects[0].y1 <= 0 && rects[0].x2 >= rt->w && rects[0].y2 >= rt->h;
    if (whole && (flags & D3DCLEAR_TARGET)) rt->buf.gpu_live = TRUE; /* nothing to keep: no upload */
    int k = gpu_target_begin(rt);
    Target *t = rt->buf.gpu;
    if (!k || !t) return;
    DWORD c32 = from_565(color);
    float col[4] = { ((c32 >> 16) & 255) / 255.0f, ((c32 >> 8) & 255) / 255.0f, (c32 & 255) / 255.0f, 1 };
    if (flags & D3DCLEAR_TARGET) {
        if (whole || !ctx1) {
            ID3D11DeviceContext_ClearRenderTargetView(ctx, t->rtv, col);
        } else {
            for (DWORD i = 0; i < count; i++) {
                D3D11_RECT r = { max(0, rects[i].x1) * k, max(0, rects[i].y1) * k, min(rt->w, rects[i].x2) * k, min(rt->h, rects[i].y2) * k };
                if (r.right > r.left && r.bottom > r.top) ID3D11DeviceContext1_ClearView(ctx1, (ID3D11View *)t->rtv, col, &r, 1);
            }
        }
    }
    Surface *z = rt->zbuffer;
    if ((flags & D3DCLEAR_ZBUFFER) && z && z->zbits) { /* the whole depth buffer: outside the viewport it is not used */
        Depth *d = depth_of(z, t->w, t->h);
        if (d) ID3D11DeviceContext_ClearDepthStencilView(ctx, d->dsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
    }
}

/* ---- text over a GPU picture ---- */

static struct {
    HBITMAP dib;
    HDC dc;
    HGDIOBJ old;
    DWORD *bits;
    int w, h, k;
    Target tex;
} ov;

HDC gpu_overlay_begin(Surface *s)
{
    Target *t = s->buf.gpu;
    if (!dev || !t || !s->buf.gpu_live) return NULL;
    if (!ov.dc || ov.w != t->w || ov.h != t->h) {
        if (ov.dc) {
            SelectObject(ov.dc, ov.old);
            DeleteDC(ov.dc);
            DeleteObject(ov.dib);
            free_target(&ov.tex);
        }
        memset(&ov, 0, sizeof ov);
        BITMAPINFOHEADER bi = { sizeof bi, t->w, -t->h, 1, 32, BI_RGB };
        void *bits = NULL;
        ov.dib = CreateDIBSection(NULL, (BITMAPINFO *)&bi, DIB_RGB_COLORS, &bits, NULL, 0);
        if (!ov.dib || !create_target(&ov.tex, t->w, t->h, FALSE)) {
            if (ov.dib) DeleteObject(ov.dib);
            memset(&ov, 0, sizeof ov);
            return NULL;
        }
        ov.bits = bits;
        ov.w = t->w;
        ov.h = t->h;
        ov.k = t->w / s->w;
        for (size_t i = 0; i < (size_t)ov.w * ov.h; i++) ov.bits[i] = 0xFF000000;
        ov.dc = CreateCompatibleDC(NULL);
        ov.old = SelectObject(ov.dc, ov.dib);
        SetGraphicsMode(ov.dc, GM_ADVANCED);
        XFORM x = { (FLOAT)ov.k, 0, 0, (FLOAT)ov.k, 0, 0 };
        SetWorldTransform(ov.dc, &x);
    }
    SetBoundsRect(ov.dc, NULL, DCB_ENABLE | DCB_RESET);
    return ov.dc;
}

BOOL gpu_overlay_end(Surface *s, HDC dc)
{
    if (!ov.dc || dc != ov.dc) return FALSE;
    GdiFlush();
    RECT b;
    UINT got = GetBoundsRect(ov.dc, &b, DCB_RESET);
    SetBoundsRect(ov.dc, NULL, DCB_DISABLE);
    Target *t = s->buf.gpu;
    if (!(got & DCB_SET) || IsRectEmpty(&b) || !t || t->w != ov.w || t->h != ov.h) return TRUE;
    /* the bounds may be in logical or device units: cover both */
    int k = ov.k;
    D3D11_RECT r = { max(0, min(b.left, b.left * k) - k), max(0, min(b.top, b.top * k) - k),
                     min(ov.w, max(b.right, b.right * k) + k), min(ov.h, max(b.bottom, b.bottom * k) + k) };
    if (r.right <= r.left || r.bottom <= r.top) return TRUE;
    if (g_log_level >= 2) log_once("GPU: first text over the 3D, %s", fmt_rect((RECT *)&r));
    D3D11_BOX box = { r.left, r.top, 0, r.right, r.bottom, 1 };
    ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)ov.tex.tex, 0, &box, ov.bits + (size_t)r.top * ov.w + r.left, ov.w * 4, 0);
    if (!s->buf.gpu_live) gpu_target_begin(s);
    set_target(t->rtv, NULL, t->w, t->h);
    ID3D11DeviceContext_RSSetScissorRects(ctx, 1, &r);
    ID3D11SamplerState *smp[2] = { sampler(FALSE, D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP), sampler(FALSE, D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP) };
    ID3D11DeviceContext_PSSetSamplers(ctx, 0, 2, smp);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &ov.tex.srv);
    ID3D11DeviceContext_OMSetBlendState(ctx, blend_overlay, NULL, 0xFFFFFFFF);
    ID3D11DeviceContext_OMSetDepthStencilState(ctx, depth_off, 0);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ID3D11DeviceContext_VSSetShader(ctx, vs_quad, NULL, 0);
    ID3D11DeviceContext_PSSetShader(ctx, ps_overlay, NULL, 0);
    ID3D11DeviceContext_Draw(ctx, 4, 0);
    for (int y = r.top; y < r.bottom; y++)
        for (int x = r.left; x < r.right; x++) ov.bits[(size_t)y * ov.w + x] = 0xFF000000;
    return TRUE;
}

/* ---- presentation ---- */

BOOL present_shot_due(void);
void present_save_shot(const WORD *px, int w, int h);

static BOOL swap_ready(HWND hwnd, int w, int h)
{
    if (swap && swap_hwnd != hwnd) {
        if (swap_rtv) ID3D11RenderTargetView_Release(swap_rtv);
        IDXGISwapChain1_Release(swap);
        swap = NULL;
        swap_rtv = NULL;
    }
    if (!swap) {
        DXGI_SWAP_CHAIN_DESC1 d = { w, h, DXGI_FORMAT_B8G8R8A8_UNORM, FALSE, { 1, 0 }, DXGI_USAGE_RENDER_TARGET_OUTPUT, 2,
                                    DXGI_SCALING_NONE, DXGI_SWAP_EFFECT_FLIP_DISCARD, DXGI_ALPHA_MODE_IGNORE, 0 };
        HRESULT hr = IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown *)dev, hwnd, &d, NULL, NULL, &swap);
        if (FAILED(hr)) {
            log_line("GPU: no swap chain (0x%08lx): showing frames with GDI", (unsigned long)hr);
            return FALSE;
        }
        IDXGIFactory2_MakeWindowAssociation(factory, hwnd, DXGI_MWA_NO_ALT_ENTER);
        swap_hwnd = hwnd;
    } else if (w != swap_w || h != swap_h) {
        if (swap_rtv) ID3D11RenderTargetView_Release(swap_rtv);
        swap_rtv = NULL;
        ID3D11DeviceContext_OMSetRenderTargets(ctx, 0, NULL, NULL);
        IDXGISwapChain1_ResizeBuffers(swap, 0, w, h, DXGI_FORMAT_UNKNOWN, 0);
    }
    swap_w = w;
    swap_h = h;
    if (!swap_rtv) {
        ID3D11Texture2D *bb = NULL;
        IDXGISwapChain1_GetBuffer(swap, 0, &IID_ID3D11Texture2D, (void **)&bb);
        if (bb) {
            ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)bb, NULL, &swap_rtv);
            ID3D11Texture2D_Release(bb);
        }
    }
    return swap_rtv != NULL;
}

BOOL gpu_present(Surface *front, HWND hwnd, const RECT *dst, BOOL smooth)
{
    if (!start()) return FALSE;
    RECT rc;
    GetClientRect(hwnd, &rc);
    if (rc.right <= 0 || rc.bottom <= 0) return TRUE;
    if (!swap_ready(hwnd, rc.right, rc.bottom)) {
        g_gpu = FALSE; /* the 3D still works on the CPU */
        gpu_to_cpu(front);
        return FALSE;
    }
    const Target *src;
    if (front->buf.gpu_live && front->buf.gpu) {
        src = front->buf.gpu;
    } else { /* a CPU picture: the low-res one, or the high-res one GDI or the CPU drew on */
        int k = front->buf.hi_live ? front->buf.hi_k : 1;
        if (frame.w != front->w * k || frame.h != front->h * k) {
            free_target(&frame);
            if (!create_target(&frame, front->w * k, front->h * k, FALSE)) return FALSE;
        }
        DWORD *px = cpu_picture(front, k);
        if (px) ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)frame.tex, 0, NULL, px, frame.w * 4, 0);
        free(px);
        src = &frame;
    }
    if (present_shot_due()) { /* tests: the frame as the game made it */
        DWORD *px = read_texture(src->tex, src->w, src->h);
        WORD *p565 = px ? malloc((size_t)src->w * src->h * 2) : NULL;
        if (p565) {
            for (size_t i = 0; i < (size_t)src->w * src->h; i++) p565[i] = to_565(px[i]);
            present_save_shot(p565, src->w, src->h);
        }
        free(p565);
        free(px);
    }
    static const float black[4] = { 0, 0, 0, 1 };
    set_target(swap_rtv, NULL, rc.right, rc.bottom);
    ID3D11DeviceContext_ClearRenderTargetView(ctx, swap_rtv, black);
    D3D11_VIEWPORT vp = { (float)dst->left, (float)dst->top, (float)(dst->right - dst->left), (float)(dst->bottom - dst->top), 0, 1 };
    ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
    D3D11_RECT all = { 0, 0, rc.right, rc.bottom };
    ID3D11DeviceContext_RSSetScissorRects(ctx, 1, &all);
    int dw = max(1, dst->right - dst->left);
    Consts c = { 0 };
    c.src_w = (float)src->w;
    c.src_h = (float)src->h;
    c.taps = min(8, (src->w + dw / 2) / dw);
    set_consts(&c);
    BOOL linear = smooth || src->w > dw;
    ID3D11SamplerState *smp[2] = { sampler(linear, D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP), sampler(FALSE, D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP) };
    ID3D11DeviceContext_PSSetSamplers(ctx, 0, 2, smp);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &src->srv);
    ID3D11DeviceContext_OMSetBlendState(ctx, blend_none, NULL, 0xFFFFFFFF);
    ID3D11DeviceContext_OMSetDepthStencilState(ctx, depth_off, 0);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ID3D11DeviceContext_VSSetShader(ctx, vs_quad, NULL, 0);
    ID3D11DeviceContext_PSSetShader(ctx, ps_copy, NULL, 0);
    ID3D11DeviceContext_Draw(ctx, 4, 0);
    ID3D11ShaderResourceView *none = NULL;
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &none);
    HRESULT hr = IDXGISwapChain1_Present(swap, 0, 0);
    if (FAILED(hr)) log_once("GPU: Present failed (0x%08lx)", (unsigned long)hr);
    return TRUE;
}

/* ---- cleanup ---- */

void gpu_free_buffer(Buffer *b)
{
    Target *t = b->gpu;
    if (!t) return;
    free_target(t);
    free(t);
    b->gpu = NULL;
    b->gpu_live = FALSE;
}

void gpu_free_surface(Surface *s)
{
    Tex *g = s->gpu_tex;
    if (g) {
        for (int i = 0; i < 2; i++) {
            if (g->srv[i]) ID3D11ShaderResourceView_Release(g->srv[i]);
            if (g->tex[i]) ID3D11Texture2D_Release(g->tex[i]);
        }
        free(g);
        s->gpu_tex = NULL;
    }
    Depth *d = s->gpu_depth;
    if (d) {
        ID3D11DepthStencilView_Release(d->dsv);
        ID3D11Texture2D_Release(d->tex);
        free(d);
        s->gpu_depth = NULL;
    }
}
