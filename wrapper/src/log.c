#include "log.h"
#include <stdio.h>
#include <stdarg.h>

static FILE *g_log;
static CRITICAL_SECTION g_lock;
static DWORD g_start;
int g_log_level = 2;

void log_open(void)
{
    char path[MAX_PATH];
    DWORD n = GetEnvironmentVariableA("SSW_LOG", path, sizeof path);
    if (n == 0 || n >= sizeof path) {
        n = GetModuleFileNameA(NULL, path, sizeof path);
        char *slash = strrchr(path, '\\');
        strcpy(slash ? slash + 1 : path, "ddraw_log.txt");
    }
    InitializeCriticalSection(&g_lock);
    g_log = fopen(path, "w");
    g_start = GetTickCount();
}

void log_close(void)
{
    if (g_log) fclose(g_log);
    g_log = NULL;
}

void log_line(const char *f, ...)
{
    if (!g_log) return;
    DWORD err = GetLastError();
    EnterCriticalSection(&g_lock);
    fprintf(g_log, "%7lu %5lu ", GetTickCount() - g_start, GetCurrentThreadId());
    va_list ap;
    va_start(ap, f);
    vfprintf(g_log, f, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
    LeaveCriticalSection(&g_lock);
    SetLastError(err);
}

void log_once(const char *f, ...)
{
    static DWORD seen[256];
    static int nseen;
    char msg[512];
    va_list ap;
    va_start(ap, f);
    vsnprintf(msg, sizeof msg, f, ap);
    va_end(ap);
    DWORD h = 2166136261u;
    for (const char *p = msg; *p; p++) h = (h ^ (BYTE)*p) * 16777619u;
    EnterCriticalSection(&g_lock);
    BOOL found = FALSE;
    for (int i = 0; i < nseen && !found; i++) found = seen[i] == h;
    if (!found && nseen < ARRAYSIZE(seen)) seen[nseen++] = h;
    LeaveCriticalSection(&g_lock);
    if (!found) log_line("%s", msg);
}

const char *fmt(const char *f, ...)
{
    static __declspec(thread) char bufs[8][512];
    static __declspec(thread) int next;
    char *b = bufs[next++ & 7];
    va_list ap;
    va_start(ap, f);
    vsnprintf(b, 512, f, ap);
    va_end(ap);
    return b;
}

const char *fmt_guid(const GUID *g)
{
    if ((ULONG_PTR)g < 0x10000) return fmt("(GUID*)%u", (unsigned)(ULONG_PTR)g);
    return fmt("{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", g->Data1, g->Data2, g->Data3,
               g->Data4[0], g->Data4[1], g->Data4[2], g->Data4[3], g->Data4[4], g->Data4[5], g->Data4[6], g->Data4[7]);
}

const char *fmt_rect(const RECT *r)
{
    if (!r) return "NULL";
    return fmt("[%ld,%ld %ldx%ld]", r->left, r->top, r->right - r->left, r->bottom - r->top);
}

DWORD log_ms(void) { return GetTickCount() - g_start; }
