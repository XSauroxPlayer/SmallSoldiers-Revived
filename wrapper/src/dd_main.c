/* Entry point of our ddraw.dll: exports, game patches (CD check), user32 hooks, crash report. */
#include "dd.h"
#include "present.h"
#include <psapi.h>
#include <intrin.h>

static HMODULE g_real;
static char g_game_dir[MAX_PATH];

/* ---- the system ddraw.dll, for the exports we do not implement (other modules may import them) ---- */

static FARPROC real_proc(const char *name)
{
    if (!g_real) {
        char path[MAX_PATH];
        GetSystemDirectoryA(path, MAX_PATH);
        lstrcatA(path, "\\ddraw.dll");
        g_real = LoadLibraryA(path);
        if (!g_real) {
            log_line("cannot load %s", path);
            ExitProcess(2);
        }
    }
    return GetProcAddress(g_real, name);
}

static const char *const fwd_names[] = {
    "AcquireDDThreadLock", "CompleteCreateSysmemSurface", "D3DParseUnknownCommand", "DDGetAttachedSurfaceLcl",
    "DDInternalLock", "DDInternalUnlock", "DSoundHelp", "DirectDrawEnumerateExA", "DirectDrawEnumerateExW",
    "DirectDrawEnumerateW", "DllCanUnloadNow", "DllGetClassObject", "GetDDSurfaceLocal", "GetOLEThunkData",
    "GetSurfaceFromDC", "RegisterSpecialCase", "ReleaseDDThreadLock", "SetAppCompatData",
};
static FARPROC fwd_procs[ARRAYSIZE(fwd_names)];

FARPROC __cdecl fwd_resolve(int i)
{
    if (!fwd_procs[i]) {
        fwd_procs[i] = real_proc(fwd_names[i]);
        log_debug("forwarding %s to the system ddraw.dll", fwd_names[i]);
    }
    return fwd_procs[i];
}

#define FWD(i, name) __declspec(naked) void fwd_##name(void) \
    { __asm push i __asm call fwd_resolve __asm add esp, 4 __asm jmp eax }
FWD(0, AcquireDDThreadLock)
FWD(1, CompleteCreateSysmemSurface)
FWD(2, D3DParseUnknownCommand)
FWD(3, DDGetAttachedSurfaceLcl)
FWD(4, DDInternalLock)
FWD(5, DDInternalUnlock)
FWD(6, DSoundHelp)
FWD(7, DirectDrawEnumerateExA)
FWD(8, DirectDrawEnumerateExW)
FWD(9, DirectDrawEnumerateW)
FWD(10, DllCanUnloadNow)
FWD(11, DllGetClassObject)
FWD(12, GetDDSurfaceLocal)
FWD(13, GetOLEThunkData)
FWD(14, GetSurfaceFromDC)
FWD(15, RegisterSpecialCase)
FWD(16, ReleaseDDThreadLock)
FWD(17, SetAppCompatData)

/* ---- our exports ---- */

static const char *caller_of(void *ret)
{
    HMODULE m;
    char name[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, ret, &m)) {
        GetModuleBaseNameA(GetCurrentProcess(), m, name, sizeof name);
        return fmt("%s+0x%lx", name, (unsigned long)((BYTE *)ret - (BYTE *)m));
    }
    return fmt("%p", ret);
}

HRESULT WINAPI px_DirectDrawCreate(GUID *guid, void **out, IUnknown *outer)
{
    log_debug("DirectDrawCreate(%s) from %s", fmt_guid(guid), caller_of(_ReturnAddress()));
    DDraw *dd;
    HRESULT hr = ddraw_create(&dd);
    *out = SUCCEEDED(hr) ? &dd->dd1 : NULL;
    return hr;
}

HRESULT WINAPI px_DirectDrawCreateEx(GUID *guid, void **out, REFIID iid, IUnknown *outer)
{
    log_line("DirectDrawCreateEx(%s) from %s: not supported", fmt_guid(iid), caller_of(_ReturnAddress()));
    *out = NULL;
    return DDERR_UNSUPPORTED;
}

HRESULT WINAPI px_DirectDrawEnumerateA(LPDDENUMCALLBACKA cb, void *ctx)
{
    cb(NULL, "Primary Display Driver", "display", ctx);
    return DD_OK;
}

HRESULT WINAPI px_DirectDrawCreateClipper(DWORD flags, void **out, IUnknown *outer)
{
    Clipper *c;
    HRESULT hr = clipper_create(&c);
    *out = SUCCEEDED(hr) ? &c->iface : NULL;
    return hr;
}

/* ---- import table hooks ---- */

void hook_iat(HMODULE mod, const char *dll, const char *fn, void *repl, void **orig)
{
    BYTE *base = (BYTE *)mod;
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return;
    for (IMAGE_IMPORT_DESCRIPTOR *d = (IMAGE_IMPORT_DESCRIPTOR *)(base + dir.VirtualAddress); d->Name; d++) {
        if (lstrcmpiA((char *)base + d->Name, dll)) continue;
        IMAGE_THUNK_DATA *names = (IMAGE_THUNK_DATA *)(base + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
        IMAGE_THUNK_DATA *addrs = (IMAGE_THUNK_DATA *)(base + d->FirstThunk);
        for (; names->u1.AddressOfData; names++, addrs++) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            IMAGE_IMPORT_BY_NAME *ibn = (IMAGE_IMPORT_BY_NAME *)(base + names->u1.AddressOfData);
            if (lstrcmpA((char *)ibn->Name, fn)) continue;
            DWORD old;
            VirtualProtect(&addrs->u1.Function, sizeof(void *), PAGE_READWRITE, &old);
            *orig = (void *)addrs->u1.Function;
            addrs->u1.Function = (ULONG_PTR)repl;
            VirtualProtect(&addrs->u1.Function, sizeof(void *), old, &old);
            return;
        }
    }
    log_line("hook_iat: %s!%s not imported", dll, fn);
}

/* ---- game patches ---- */

/* The CD check (thiscall on the options object) looks for X:\Content\SSCookie.ss on every CD drive, stores
   "X:" in the std::string at this+0x34 and returns TRUE, or quits. Ours points it at the game folder. */
#define CDCHECK_ADDR 0x49f600
static const BYTE cdcheck_bytes[] = { 0x6a, 0xff, 0x68, 0x95, 0x1e, 0x4e, 0x00 };

typedef void *(__fastcall *string_assign_fn)(void *self, void *unused, const char *s, size_t n);
static string_assign_fn string_assign;

static BOOL __fastcall cd_check(void *options)
{
    string_assign((BYTE *)options + 0x34, NULL, g_game_dir, lstrlenA(g_game_dir));
    log_line("CD check: content root is %s", g_game_dir);
    return TRUE;
}

static void patch_jump(DWORD at, void *to)
{
    BYTE *p = (BYTE *)(ULONG_PTR)at;
    DWORD old;
    VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old);
    p[0] = 0xE9;
    *(DWORD *)(p + 1) = (DWORD)((BYTE *)to - (p + 5));
    VirtualProtect(p, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 5);
}

/* The game's own diagnostic log (device choice, video modes...) normally goes nowhere: copy it to ours. */
#define GAMELOG_ADDR 0x441200
static const BYTE gamelog_bytes[] = { 0x8b, 0x4c, 0x24, 0x08, 0x81, 0xec, 0x00, 0x04, 0x00, 0x00 };

static void __cdecl game_log(void *self, const char *format, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, format);
    wvsprintfA(buf, format, ap);
    va_end(ap);
    for (char *e = buf + lstrlenA(buf); e > buf && (e[-1] == '\n' || e[-1] == '\r'); ) *--e = 0;
    log_debug("game: %s", buf);
}

static void patch_game(void)
{
    if (!memcmp((void *)GAMELOG_ADDR, gamelog_bytes, sizeof gamelog_bytes)) patch_jump(GAMELOG_ADDR, game_log);

    if (memcmp((void *)CDCHECK_ADDR, cdcheck_bytes, sizeof cdcheck_bytes)) {
        log_line("CD check not found at 0x%x: unknown SmallSoldiers.exe, not patched", CDCHECK_ADDR);
        return;
    }
    HMODULE msvcp = GetModuleHandleA("MSVCP50.DLL");
    string_assign = msvcp ? (string_assign_fn)GetProcAddress(msvcp,
        "?assign@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@PBDI@Z") : NULL;
    if (!string_assign) {
        log_line("MSVCP50 string assign not found: CD check not patched");
        return;
    }
    patch_jump(CDCHECK_ADDR, cd_check);
    log_line("CD check patched");
}

/* ---- watchdog ---- */

volatile LONG g_stat_frames, g_stat_draws, g_stat_blts, g_stat_locks, g_stat_rt2d;

/* 2D writes to a 3D render target matter for rendering the 3D at a higher resolution */
void stat_2d_write(Surface *s)
{
    if (s->caps & DDSCAPS_3DDEVICE) g_stat_rt2d++;
}
static HANDLE g_main_thread;

static DWORD WINAPI watchdog(void *arg)
{
    LONG last[5] = { 0 };
    for (;;) {
        Sleep(2000);
        LONG now[5] = { g_stat_frames, g_stat_draws, g_stat_blts, g_stat_locks, g_stat_rt2d };
        LONG d[5];
        for (int i = 0; i < 5; i++) d[i] = now[i] - last[i], last[i] = now[i];
        if (d[0] || d[1] || d[2] || d[3]) {
            log_line("last 2 s: %ld frames, %ld draws, %ld blits, %ld locks, %ld 2D writes to 3D targets", d[0], d[1],
                     d[2], d[3], d[4]);
            continue;
        }
        CONTEXT c = { 0 };
        c.ContextFlags = CONTEXT_CONTROL;
        if (SuspendThread(g_main_thread) != (DWORD)-1) {
            GetThreadContext(g_main_thread, &c);
            ResumeThread(g_main_thread);
            const ULONG_PTR *sp = (const ULONG_PTR *)c.Esp;
            char trail[512] = "";
            int n = 0;
            for (int i = 0; i < 48 && n < 6; i++) {
                if (!IsBadReadPtr(sp + i, 4) && sp[i] >= 0x401000 && sp[i] < 0x500000) {
                    lstrcatA(trail, fmt(" %08lx", (unsigned long)sp[i]));
                    n++;
                }
            }
            log_line("idle 2 s: main thread at %s, exe addresses on stack:%s", caller_of((void *)c.Eip), trail);
        }
    }
}

/* ---- crash report ---- */

static LONG g_crashes;

static LONG CALLBACK on_exception(EXCEPTION_POINTERS *ep)
{
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != EXCEPTION_STACK_OVERFLOW)
        return EXCEPTION_CONTINUE_SEARCH;
    if (InterlockedIncrement(&g_crashes) > 3) return EXCEPTION_CONTINUE_SEARCH;
    const CONTEXT *c = ep->ContextRecord;
    const ULONG_PTR *info = ep->ExceptionRecord->ExceptionInformation;
    log_line("EXCEPTION 0x%08lx at %s (%s address %p)", code, caller_of(ep->ExceptionRecord->ExceptionAddress),
             info[0] == 1 ? "writing" : info[0] == 8 ? "executing" : "reading", (void *)info[1]);
    log_line("  eax %08lx ebx %08lx ecx %08lx edx %08lx esi %08lx edi %08lx ebp %08lx esp %08lx",
             c->Eax, c->Ebx, c->Ecx, c->Edx, c->Esi, c->Edi, c->Ebp, c->Esp);
    if (c->Eip == 0x40cf83 && !IsBadReadPtr((void *)(c->Edx + 0x18), 4)) { /* no 3D device chosen: dump the table */
        BYTE *table = *(BYTE **)(c->Edx + 0x18);
        for (int i = 0; table && i < 4; i++) {
            BYTE *e = table + 0x20 + i * 0xec, *alt = table + 0x3d8 + i * 0xec;
            log_line("  device %d: valid %d hw %d modes %d | alternate valid %d", i, e[0], e[1],
                     *(DWORD *)(e + 0xd8) ? (int)((*(DWORD *)(e + 0xdc) - *(DWORD *)(e + 0xd8)) / 12) : 0, alt[0]);
        }
        if (table) log_line("  alternate driver count %lu", *(DWORD *)(table + 0x3d0));
    }
    const ULONG_PTR *sp = (const ULONG_PTR *)c->Esp;
    for (int i = 0; i < 64; i++) {
        HMODULE m;
        if (!IsBadReadPtr(sp + i, 4) &&
            GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (void *)sp[i], &m))
            log_line("  stack[%d] %s", i, caller_of((void *)sp[i]));
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, void *reserved)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        GetModuleFileNameA(NULL, g_game_dir, MAX_PATH);
        char *slash = strrchr(g_game_dir, '\\');
        if (slash) *slash = 0;
        SetCurrentDirectoryA(g_game_dir);
        char ini[MAX_PATH], level[8];
        wsprintfA(ini, "%s\\smallsoldiers.ini", g_game_dir);
        g_log_level = GetEnvironmentVariableA("SSW_LOG_LEVEL", level, sizeof level) ? atoi(level)
                                                                                    : GetPrivateProfileIntA("debug", "log", 1, ini);
        if (g_log_level > 0) log_open();
        log_line("Small Soldiers ddraw.dll attached, game folder %s", g_game_dir);
        present_config(ini);
        AddVectoredExceptionHandler(1, on_exception);
        patch_game();
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_main_thread, 0, FALSE, DUPLICATE_SAME_ACCESS);
        if (g_log_level >= 2) CloseHandle(CreateThread(NULL, 0, watchdog, NULL, 0, NULL));
        present_install_hooks(GetModuleHandleA(NULL));
        input_install_hooks(GetModuleHandleA(NULL), FALSE, ini);
    } else if (reason == DLL_PROCESS_DETACH) {
        log_close();
    }
    return TRUE;
}
