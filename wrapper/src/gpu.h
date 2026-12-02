/* Direct3D 11 back end: draws the game's 3D on the GPU and shows every frame through a swap chain.
   Transform, lighting and clipping stay in raster.c; the GPU gets screen-space vertices. */
#pragma once
#include "dd.h"

extern BOOL g_gpu;                      /* the GPU back end is wanted (renderer=gpu) and working */

/* Pixel state of one draw call (values are the Direct3D 5 render states). */
typedef struct {
    Surface *rt;
    Surface *tex;                       /* NULL: untextured; its tex_argb must be current */
    BOOL colorkey;                      /* drop texels matching the texture's source color key */
    BOOL bilinear;
    int addru, addrv, tblend;
    BOOL tex_alpha;
    BOOL zenable, zwrite;
    int zfunc;
    BOOL blend;
    int srcb, dstb;
    BOOL atest;
    int afunc, aref;
    BOOL spec, fog, flat;
    DWORD fog_color;
    RECT scissor;                       /* in target pixels at the render scale */
} GpuState;

/* Vertices as raster.c has them after projection: x, y in target pixels (centers at integers), z 0..1,
   1/w, colors r g b a 0..255, specular r g b 0..255 and fog 0..1, u, v. */
#define GPU_VERTEX_FLOATS 14

BOOL gpu_ready(HWND hwnd);              /* starts the device on first use; FALSE: stay on the CPU */
int gpu_target_begin(Surface *rt);      /* the GPU picture of rt becomes current; returns the render scale */
enum { GPU_POINTS = 1, GPU_LINES = 2, GPU_TRIANGLES = 4 }; /* as D3D11_PRIMITIVE_TOPOLOGY lists */
void gpu_draw(const GpuState *st, int topology, const float *verts, int nverts);
void gpu_clear(Surface *rt, DWORD count, const D3DRECT *rects, DWORD flags, WORD color);
void gpu_clear_depth(Surface *z);       /* the z-buffer surface was filled (Blt DEPTHFILL) */
void gpu_to_cpu(Surface *s);            /* before CPU access: the GPU picture goes back to hi (or bits) */
HDC gpu_overlay_begin(Surface *s);      /* GetDC for text over a GPU picture: GDI draws on a transparent layer */
BOOL gpu_overlay_end(Surface *s, HDC dc); /* ReleaseDC: lays the layer over the picture; FALSE: not ours */
BOOL gpu_present(Surface *front, HWND hwnd, const RECT *dst, BOOL smooth);
void gpu_free_surface(Surface *s);
void gpu_free_buffer(Buffer *b);
