/* Shows the game's 16-bit picture scaled into its window (borderless full screen or a normal window) and
   maps the mouse between the real window and the game's virtual screen (the display mode it set). */
#include "dd.h"
#include "present.h"
#include "gpu.h"
#include <stdlib.h>

static struct {
    BOOL windowed;
    BOOL smooth;
    BOOL integer_scale;
    BOOL capture_mouse;         /* honor the game's ClipCursor and exclusive mouse */
    int render_scale;           /* 3D at this many times the game's resolution; 0 = fit the screen */
} cfg = { FALSE, FALSE, TRUE, TRUE, 0 };

static HWND g_hwnd;
static int g_vw = 640, g_vh = 480;      /* virtual screen = the game's display mode */
static RECT g_dst;                      /* picture rect in client coordinates */
static BOOL g_placing;                  /* we are moving the window ourselves */

static BOOL (WINAPI *real_SetWindowPos)(HWND, HWND, int, int, int, int, UINT);
static BOOL (WINAPI *real_GetCursorPos)(POINT *);
static BOOL (WINAPI *real_ClipCursor)(const RECT *);
static BOOL (WINAPI *real_ScreenToClient)(HWND, POINT *);
static BOOL (WINAPI *real_ClientToScreen)(HWND, POINT *);
static BOOL (WINAPI *real_PeekMessageA)(MSG *, HWND, UINT, UINT, UINT);

void present_config(const char *ini)
{
    char buf[32];
    GetPrivateProfileStringA("display", "mode", "fullscreen", buf, sizeof buf, ini);
    cfg.windowed = !lstrcmpiA(buf, "window") || !lstrcmpiA(buf, "windowed");
    GetPrivateProfileStringA("display", "filter", "sharp", buf, sizeof buf, ini);
    cfg.smooth = !lstrcmpiA(buf, "smooth");
    cfg.integer_scale = GetPrivateProfileIntA("display", "integer_scale", 1, ini) != 0;
    cfg.render_scale = GetPrivateProfileIntA("display", "render_scale", 0, ini);
    GetPrivateProfileStringA("display", "renderer", "gpu", buf, sizeof buf, ini);
    g_gpu = lstrcmpiA(buf, "cpu") != 0;
    GetPrivateProfileStringA("mouse", "capture", "auto", buf, sizeof buf, ini);
    cfg.capture_mouse = !lstrcmpiA(buf, "auto") ? !cfg.windowed : !lstrcmpiA(buf, "on") || !lstrcmpiA(buf, "1");
    log_line("display: %s, %s, filter %s, integer scale %d, render scale %d (0 = fit), mouse capture %d",
             cfg.windowed ? "window" : "fullscreen", g_gpu ? "GPU" : "CPU", cfg.smooth ? "smooth" : "sharp",
             cfg.integer_scale, cfg.render_scale, cfg.capture_mouse);
}

BOOL present_capture_mouse(void) { return cfg.capture_mouse; }

/* ---- geometry ---- */

static void fit_picture(void)
{
    RECT rc;
    GetClientRect(g_hwnd, &rc);
    int aw = rc.right, ah = rc.bottom, w, h;
    int k = min(aw / g_vw, ah / g_vh);
    if (cfg.integer_scale && k >= 1) {
        w = g_vw * k;
        h = g_vh * k;
    } else if (aw * g_vh > ah * g_vw) {
        h = ah;
        w = ah * g_vw / g_vh;
    } else {
        w = aw;
        h = aw * g_vh / g_vw;
    }
    SetRect(&g_dst, (aw - w) / 2, (ah - h) / 2, (aw - w) / 2 + w, (ah - h) / 2 + h);
}

static void place_window(void)
{
    MONITORINFO mi = { sizeof mi };
    GetMonitorInfoA(MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTOPRIMARY), &mi);
    g_placing = TRUE;
    if (cfg.windowed) {
        RECT work = mi.rcWork;
        int k = max(1, min((work.right - work.left) * 9 / 10 / g_vw, (work.bottom - work.top) * 9 / 10 / g_vh));
        RECT r = { 0, 0, g_vw * k, g_vh * k };
        DWORD style = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
        SetWindowLongA(g_hwnd, GWL_STYLE, style);
        SetWindowLongA(g_hwnd, GWL_EXSTYLE, GetWindowLongA(g_hwnd, GWL_EXSTYLE) & ~WS_EX_TOPMOST);
        AdjustWindowRect(&r, style, FALSE);
        int w = r.right - r.left, h = r.bottom - r.top;
        real_SetWindowPos(g_hwnd, HWND_NOTOPMOST, work.left + ((work.right - work.left) - w) / 2,
                          work.top + ((work.bottom - work.top) - h) / 2, w, h, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    } else {
        RECT m = mi.rcMonitor;
        SetWindowLongA(g_hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        real_SetWindowPos(g_hwnd, HWND_TOP, m.left, m.top, m.right - m.left, m.bottom - m.top,
                          SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    }
    g_placing = FALSE;
    fit_picture();
    InvalidateRect(g_hwnd, NULL, TRUE);
}

void present_set_mode(HWND hwnd, int w, int h)
{
    if (hwnd) g_hwnd = hwnd;
    g_vw = w;
    g_vh = h;
    if (g_hwnd) place_window();
    int fit = g_hwnd ? (g_dst.right - g_dst.left) / g_vw : 1;
    g_render_scale = max(1, min(g_gpu ? 8 : 4, cfg.render_scale > 0 ? cfg.render_scale : fit));
    log_debug("mode %dx%d: 3D drawn at %dx%d", w, h, w * g_render_scale, h * g_render_scale);
}

/* client point of the game window -> virtual screen point */
static POINT to_virtual(POINT c)
{
    int dw = g_dst.right - g_dst.left, dh = g_dst.bottom - g_dst.top;
    POINT v = { 0, 0 };
    if (dw > 0 && dh > 0) {
        v.x = MulDiv(c.x - g_dst.left, g_vw, dw);
        v.y = MulDiv(c.y - g_dst.top, g_vh, dh);
    }
    v.x = max(0, min(g_vw - 1, v.x));
    v.y = max(0, min(g_vh - 1, v.y));
    return v;
}

/* ---- frames ---- */

/* Tests: with SSW_SHOTS=n in the environment, every n seconds the shown frame is saved as shots\<ms>.bmp
   next to the game, so tests can see the game even when its window is covered. */
BOOL present_shot_due(void)
{
    static DWORD every, next;
    if (!every) {
        char v[16];
        every = GetEnvironmentVariableA("SSW_SHOTS", v, sizeof v) ? max(1, atoi(v)) * 1000 : MAXDWORD;
        next = GetTickCount() + every;
    }
    if (every == MAXDWORD || GetTickCount() < next) return FALSE;
    next += every;
    return TRUE;
}

void present_save_shot(const WORD *px, int w, int h)
{
    char path[MAX_PATH];
    GetModuleFileNameA(NULL, path, MAX_PATH);
    lstrcpyA(strrchr(path, '\\') + 1, "shots");
    CreateDirectoryA(path, NULL);
    wsprintfA(path + lstrlenA(path), "\\%06lu.bmp", log_ms());
    HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    int row = (w * 3 + 3) & ~3;
    BITMAPFILEHEADER fh = { 0x4D42, sizeof fh + sizeof(BITMAPINFOHEADER) + row * h, 0, 0, sizeof fh + sizeof(BITMAPINFOHEADER) };
    BITMAPINFOHEADER ih = { sizeof ih, w, -h, 1, 24, BI_RGB };
    BYTE *line = calloc(1, row);
    DWORD n;
    WriteFile(f, &fh, sizeof fh, &n, NULL);
    WriteFile(f, &ih, sizeof ih, &n, NULL);
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            WORD p = px[y * w + x];
            line[x * 3] = (BYTE)((p & 31) << 3);
            line[x * 3 + 1] = (BYTE)(((p >> 5) & 63) << 2);
            line[x * 3 + 2] = (BYTE)((p >> 11) << 3);
        }
        WriteFile(f, line, row, &n, NULL);
    }
    free(line);
    CloseHandle(f);
}

/* With capture on, the cursor stays inside the picture while the game is in front. The game's exclusive
   DirectInput mouse would do it too, but on Windows 11 it freezes the cursor the game reads its position from. */
static void confine_cursor(void)
{
    static BOOL clipped;
    if (!cfg.capture_mouse) return;
    if (GetForegroundWindow() != g_hwnd || IsIconic(g_hwnd)) {
        if (clipped) real_ClipCursor(NULL);
        clipped = FALSE;
        return;
    }
    POINT a = { g_dst.left, g_dst.top }, b = { g_dst.right, g_dst.bottom };
    real_ClientToScreen(g_hwnd, &a);
    real_ClientToScreen(g_hwnd, &b);
    RECT want = { a.x, a.y, b.x, b.y }, now;
    GetClipCursor(&now);
    if (!clipped || !EqualRect(&want, &now)) real_ClipCursor(&want);
    clipped = TRUE;
}

void present_frame(Surface *front)
{
    g_stat_frames++;
    if (!g_hwnd || !front->buf.bits) return;
    RECT rc;
    GetClientRect(g_hwnd, &rc);
    if (rc.right <= 0 || rc.bottom <= 0) return;
    static RECT last_client;
    if (!EqualRect(&rc, &last_client)) {
        last_client = rc;
        fit_picture();
    }
    confine_cursor();
    if (g_gpu && gpu_present(front, g_hwnd, &g_dst, cfg.smooth)) return;
    if (front->buf.gpu_live) gpu_to_cpu(front);
    BOOL hi = front->buf.hi_live;
    int sw = hi ? front->w * front->buf.hi_k : front->w, sh = hi ? front->h * front->buf.hi_k : front->h;
    const void *bits = hi ? (const void *)front->buf.hi : front->buf.bits;
    if ((hi || front->pitch == front->w * 2) && present_shot_due()) present_save_shot(bits, sw, sh);
    struct { BITMAPINFOHEADER h; DWORD masks[3]; } bi = { { sizeof bi.h, sw, -sh, 1, 16, BI_BITFIELDS } };
    bi.masks[0] = 0xF800;
    bi.masks[1] = 0x07E0;
    bi.masks[2] = 0x001F;
    HDC dc = GetDC(g_hwnd);
    HBRUSH black = GetStockObject(BLACK_BRUSH);
    RECT bars[4] = {
        { 0, 0, rc.right, g_dst.top }, { 0, g_dst.bottom, rc.right, rc.bottom },
        { 0, g_dst.top, g_dst.left, g_dst.bottom }, { g_dst.right, g_dst.top, rc.right, g_dst.bottom },
    };
    for (int i = 0; i < 4; i++) if (!IsRectEmpty(&bars[i])) FillRect(dc, &bars[i], black);
    SetStretchBltMode(dc, cfg.smooth ? HALFTONE : COLORONCOLOR);
    if (cfg.smooth) SetBrushOrgEx(dc, 0, 0, NULL);
    StretchDIBits(dc, g_dst.left, g_dst.top, g_dst.right - g_dst.left, g_dst.bottom - g_dst.top, 0, 0, sw, sh, bits,
                  (BITMAPINFO *)&bi, DIB_RGB_COLORS, SRCCOPY);
    ReleaseDC(g_hwnd, dc);
}

/* ---- hooks on the game's user32 imports ---- */

static BOOL is_game(HWND h) { return g_hwnd && h == g_hwnd; }

static BOOL WINAPI my_SetWindowPos(HWND h, HWND after, int x, int y, int cx, int cy, UINT flags)
{
    if (is_game(h) && !g_placing) {
        log_debug("game SetWindowPos %d,%d %dx%d flags 0x%x: keeping our placement", x, y, cx, cy, flags);
        return TRUE;
    }
    return real_SetWindowPos(h, after, x, y, cx, cy, flags);
}

/* The game believes its window is the whole screen at the display mode size: screen == client == virtual. */
static BOOL WINAPI my_GetCursorPos(POINT *p)
{
    if (!real_GetCursorPos(p)) return FALSE;
    if (g_hwnd) {
        real_ScreenToClient(g_hwnd, p);
        *p = to_virtual(*p);
    }
    return TRUE;
}

static BOOL WINAPI my_ScreenToClient(HWND h, POINT *p) { return is_game(h) ? TRUE : real_ScreenToClient(h, p); }
static BOOL WINAPI my_ClientToScreen(HWND h, POINT *p) { return is_game(h) ? TRUE : real_ClientToScreen(h, p); }

static BOOL WINAPI my_ClipCursor(const RECT *r)
{
    if (!cfg.capture_mouse) return TRUE;
    if (!r || !g_hwnd) return real_ClipCursor(r);
    /* clip to the picture: the virtual rect scaled into the window */
    int dw = g_dst.right - g_dst.left, dh = g_dst.bottom - g_dst.top;
    RECT s = { g_dst.left + MulDiv(r->left, dw, g_vw), g_dst.top + MulDiv(r->top, dh, g_vh),
               g_dst.left + MulDiv(r->right + 1, dw, g_vw), g_dst.top + MulDiv(r->bottom + 1, dh, g_vh) };
    POINT a = { s.left, s.top }, b = { s.right, s.bottom };
    real_ClientToScreen(g_hwnd, &a);
    real_ClientToScreen(g_hwnd, &b);
    RECT out = { a.x, a.y, b.x, b.y };
    return real_ClipCursor(&out);
}

static BOOL WINAPI my_PeekMessageA(MSG *m, HWND h, UINT mn, UINT mx, UINT rm)
{
    BOOL r = real_PeekMessageA(m, h, mn, mx, rm);
    if (g_hwnd) confine_cursor();
    if (r && is_game(m->hwnd) && m->message >= WM_MOUSEFIRST && m->message <= WM_MOUSELAST && m->message != WM_MOUSEWHEEL) {
        POINT c = { (short)LOWORD(m->lParam), (short)HIWORD(m->lParam) };
        POINT v = to_virtual(c);
        m->lParam = MAKELPARAM(v.x, v.y);
        m->pt = v;
    }
    return r;
}

void present_install_hooks(HMODULE exe)
{
    hook_iat(exe, "user32.dll", "SetWindowPos", my_SetWindowPos, (void **)&real_SetWindowPos);
    hook_iat(exe, "user32.dll", "GetCursorPos", my_GetCursorPos, (void **)&real_GetCursorPos);
    hook_iat(exe, "user32.dll", "ClipCursor", my_ClipCursor, (void **)&real_ClipCursor);
    hook_iat(exe, "user32.dll", "ScreenToClient", my_ScreenToClient, (void **)&real_ScreenToClient);
    hook_iat(exe, "user32.dll", "ClientToScreen", my_ClientToScreen, (void **)&real_ClientToScreen);
    hook_iat(exe, "user32.dll", "PeekMessageA", my_PeekMessageA, (void **)&real_PeekMessageA);
    /* functions we need even if the exe does not import them */
    HMODULE u = GetModuleHandleA("user32.dll");
    if (!real_SetWindowPos) real_SetWindowPos = (void *)GetProcAddress(u, "SetWindowPos");
    if (!real_GetCursorPos) real_GetCursorPos = (void *)GetProcAddress(u, "GetCursorPos");
    if (!real_ClipCursor) real_ClipCursor = (void *)GetProcAddress(u, "ClipCursor");
    if (!real_ScreenToClient) real_ScreenToClient = (void *)GetProcAddress(u, "ScreenToClient");
    if (!real_ClientToScreen) real_ClientToScreen = (void *)GetProcAddress(u, "ClientToScreen");
    if (!real_PeekMessageA) real_PeekMessageA = (void *)GetProcAddress(u, "PeekMessageA");
}
